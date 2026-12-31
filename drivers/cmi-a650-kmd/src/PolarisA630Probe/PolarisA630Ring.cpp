// SPDX-License-Identifier: MIT
#include "NativeAdrenoRing.h"
#include "AdrenoPM4.h"

namespace {
enum : uint32_t {
  kRbbmStatus = 0x0210,
  kCpRbBaseLo = 0x0800,
  kCpRbBaseHi = 0x0801,
  kCpRbCntl = 0x0802,
  kCpRbRptrAddrLo = 0x0804,
  kCpRbRptrAddrHi = 0x0805,
  kCpRbRptr = 0x0806,
  kCpRbWptr = 0x0807,
  kCpHwFault = 0x0821,
  kCpStatus1 = 0x0825,
  kCpScratch2 = 0x0885,
  kCpWaitForIdle = 0x26,
  kCpEventWrite = 0x46,
  kCpSmmuTableUpdate = 0x53,
  kCacheFlushTs = 4,
  kCacheInvalidate = 0x31,
  kEventIrq = 0x80000000u,
};

size_t emitPkt7(uint32_t *words, size_t at, uint32_t op, const uint32_t *payload,
                uint32_t count) {
  if (AdrenoPM4Type7(op, count, &words[at]) != AdrenoPM4Success) return 0;
  for (uint32_t i = 0; i < count; ++i) words[at + 1 + i] = payload[i];
  return at + 1 + count;
}
} // namespace

IOReturn NativeAdrenoRing::poison() {
  poisoned_ = true;
  return kIOReturnIOError;
}

IOReturn NativeAdrenoRing::writeWptr(uint32_t value) {
  if (io_.write32(io_.cookie, kCpRbWptr, value)) return poison();
  return io_.barrier(io_.cookie) ? poison() : kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::readRptr(uint32_t *out) {
  if (io_.read32(io_.cookie, kCpRbRptr, out)) return poison();
  rptr_shadow_ = *out;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::program() {
  if (io_.write32(io_.cookie, kCpRbBaseLo, static_cast<uint32_t>(ring_iova_)) ||
      io_.write32(io_.cookie, kCpRbBaseHi, static_cast<uint32_t>(ring_iova_ >> 32)) ||
      io_.write32(io_.cookie, kCpRbCntl, control_) ||
      io_.write32(io_.cookie, kCpRbRptrAddrLo, static_cast<uint32_t>(fence_iova_)) ||
      io_.write32(io_.cookie, kCpRbRptrAddrHi, static_cast<uint32_t>(fence_iova_ >> 32))) {
    return poison();
  }
  return io_.barrier(io_.cookie) ? poison() : kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::attach(const NativeAdrenoRingIo *io,
                                  const NativeAdrenoRingCache *cache,
                                  void *ring, size_t ring_bytes, uint64_t ring_iova,
                                  void *fence, size_t fence_bytes, uint64_t fence_iova) {
  if (attached_ || poisoned_ || ring_ || fence_) return kIOReturnBusy;
  if (!io || !io->write32 || !io->read32 || !io->barrier || !cache ||
      !cache->publish || !cache->acquire || !ring || !fence ||
      ring_bytes < 8192 || ring_bytes > (1u << 20) || (ring_bytes & (ring_bytes - 1)) ||
      ((ring_iova | ring_bytes) & (ring_bytes - 1)) || (ring_iova & 4095) ||
      fence_bytes < 64 || (fence_iova & 7)) {
    return kIOReturnBadArgument;
  }
  io_ = *io;
  cache_ = *cache;
  ring_ = static_cast<volatile uint32_t *>(ring);
  fence_ = static_cast<volatile uint32_t *>(fence);
  ring_bytes_ = ring_bytes;
  fence_bytes_ = fence_bytes;
  ring_iova_ = ring_iova;
  fence_iova_ = fence_iova;
  uint32_t log2_qw = 0;
  for (size_t q = ring_bytes_ >> 3; q > 1; q >>= 1) ++log2_qw;
  control_ = (1u << 27) | (2u << 8) | (log2_qw & 0x3fu);
  uint32_t rptr = 0;
  if (readRptr(&rptr)) return kIOReturnIOError;
  next_ = rptr & static_cast<uint32_t>(ring_bytes_ / 4 - 1);
  completed_ = 0;
  seqno_ = 0;
  attached_ = true;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::attachSecondary(const NativeAdrenoRingIo *,
                                           const NativeAdrenoRingCache *, void *,
                                           size_t, uint64_t, void *, size_t, uint64_t) {
  return kIOReturnUnsupported;
}

IOReturn NativeAdrenoRing::detach() {
  if (!attached_) return kIOReturnNotReady;
  if (poisoned_ || seqno_ != completed_) return kIOReturnBusy;
  attached_ = false;
  ring_ = nullptr;
  fence_ = nullptr;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::setPreempt(uint64_t, uint64_t, uint64_t) {
  return kIOReturnUnsupported;
}

IOReturn NativeAdrenoRing::resetExecutedTable(uint64_t ttbr0) {
  table_ = ttbr0;
  table_pending_ = false;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::executedTable(uint64_t *ttbr0) {
  if (!ttbr0) return kIOReturnBadArgument;
  *ttbr0 = table_;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::restoreWptr() { return kIOReturnSuccess; }
IOReturn NativeAdrenoRing::writePreemptRecord(uint8_t *) const { return kIOReturnUnsupported; }
IOReturn NativeAdrenoRing::writePreemptWptr(uint8_t *) const { return kIOReturnUnsupported; }
void NativeAdrenoRing::initPreemptPage() {}

IOReturn NativeAdrenoRing::emitPrologue(uint32_t at, bool reset, bool table,
                                        uint32_t *end, uint32_t) {
  const uint32_t mask = static_cast<uint32_t>(ring_bytes_ / 4 - 1);
  uint32_t words[16]{};
  size_t n = emitPkt7(words, 0, kCpWaitForIdle, nullptr, 0);
  if (reset && table) {
    const uint32_t upd[4] = {
        static_cast<uint32_t>(table_), static_cast<uint32_t>(table_ >> 32), 0u, 0u};
    n = emitPkt7(words, n, kCpSmmuTableUpdate, upd, 4);
    if (n) n = emitPkt7(words, n, kCpWaitForIdle, nullptr, 0);
    const uint32_t inv = kCacheInvalidate;
    if (n) n = emitPkt7(words, n, kCpEventWrite, &inv, 1);
    if (n) n = emitPkt7(words, n, kCpWaitForIdle, nullptr, 0);
  }
  if (!n) return poison();
  for (size_t i = 0; i < n; ++i) ring_[(at + i) & mask] = words[i];
  *end = (at + static_cast<uint32_t>(n)) & mask;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::emitFence(uint32_t at, uint32_t seqno, uint32_t *end) {
  const uint32_t mask = static_cast<uint32_t>(ring_bytes_ / 4 - 1);
  uint32_t words[13]{};
  if (AdrenoPM4Type7(kCpEventWrite, 4, &words[0]) != AdrenoPM4Success ||
      AdrenoPM4Type7(kCpWaitForIdle, 0, &words[5]) != AdrenoPM4Success ||
      AdrenoPM4Type4(kCpScratch2, 1, &words[6]) != AdrenoPM4Success ||
      AdrenoPM4Type7(kCpEventWrite, 4, &words[8]) != AdrenoPM4Success) {
    return poison();
  }
  const uint64_t at8 = fence_iova_ + 8;
  words[1] = 29u; /* PC_CCU_FLUSH_COLOR_TS */
  words[2] = static_cast<uint32_t>(at8);
  words[3] = static_cast<uint32_t>(at8 >> 32);
  words[4] = seqno;
  const uint64_t at4 = fence_iova_ + 4;
  words[7] = seqno;
  words[9] = kCacheFlushTs | kEventIrq;
  words[10] = static_cast<uint32_t>(at4);
  words[11] = static_cast<uint32_t>(at4 >> 32);
  words[12] = seqno;
  for (uint32_t i = 0; i < 13; ++i) ring_[(at + i) & mask] = words[i];
  *end = (at + 13u) & mask;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::emitFramedFence(uint32_t at, uint32_t seqno, uint32_t *end) {
  return emitFence(at, seqno, end);
}

IOReturn NativeAdrenoRing::emitFramedFence(uint32_t at, uint32_t seqno, uint32_t *end, bool) {
  return emitFence(at, seqno, end);
}

IOReturn NativeAdrenoRing::submitWords(const uint32_t *words, size_t word_count,
                                       uint32_t number, bool framed, bool,
                                       uint32_t *issued) {
  if (!attached_ || poisoned_) return kIOReturnNotReady;
  if ((!words && word_count) || !issued || word_count > (ring_bytes_ / 4 - 32)) {
    return kIOReturnBadArgument;
  }
  uint32_t rptr = 0;
  if (readRptr(&rptr)) return kIOReturnIOError;
  const uint32_t mask = static_cast<uint32_t>(ring_bytes_ / 4 - 1);
  const uint32_t used = (next_ - rptr) & mask;
  const uint32_t needed = static_cast<uint32_t>(word_count) + 32u;
  if (used + needed >= (ring_bytes_ / 4)) return kIOReturnBusy;

  uint32_t cur = next_;
  if (framed) {
    const bool do_reset = reset_pending_;
    const bool do_table = table_pending_;
    if (emitPrologue(cur, do_reset, do_table, &cur, number)) return kIOReturnIOError;
    reset_pending_ = false;
    table_pending_ = false;
  }
  for (size_t i = 0; i < word_count; ++i) {
    ring_[(cur + i) & mask] = words[i];
  }
  cur = (cur + static_cast<uint32_t>(word_count)) & mask;
  if (emitFence(cur, number, &cur)) return kIOReturnIOError;
  if (cache_.publish(cache_.cookie, ring_, ring_bytes_)) return poison();
  next_ = cur;
  seqno_ = number;
  ++submissions_;
  *issued = number;
  return writeWptr(next_);
}

IOReturn NativeAdrenoRing::submit(const uint32_t *words, size_t word_count, uint32_t *fence) {
  return submitWords(words, word_count, seqno_ + 1u, false, true, fence);
}

IOReturn NativeAdrenoRing::submitFramed(const uint32_t *words, size_t word_count, uint32_t *fence) {
  return submitWords(words, word_count, seqno_ + 1u, true, true, fence);
}

IOReturn NativeAdrenoRing::submitFramed(const uint32_t *words, size_t word_count,
                                        uint32_t fence, uint32_t *issued) {
  return submitWords(words, word_count, fence, true, true, issued);
}

IOReturn NativeAdrenoRing::submitUnfenced(const uint32_t *words, size_t word_count) {
  if (!attached_ || poisoned_) return kIOReturnNotReady;
  if ((!words && word_count) || word_count > (ring_bytes_ / 4 - 8)) return kIOReturnBadArgument;
  const uint32_t mask = static_cast<uint32_t>(ring_bytes_ / 4 - 1);
  for (size_t i = 0; i < word_count; ++i) ring_[(next_ + i) & mask] = words[i];
  next_ = (next_ + static_cast<uint32_t>(word_count)) & mask;
  if (cache_.publish(cache_.cookie, ring_, ring_bytes_)) return poison();
  return writeWptr(next_);
}

IOReturn NativeAdrenoRing::idle(const NativeAdrenoRingClock *clock, uint32_t timeout_us) {
  if (!attached_ || poisoned_) return kIOReturnNotReady;
  if (!clock || !clock->now_us) return kIOReturnBadArgument;
  const uint64_t start = clock->now_us(clock->cookie);
  for (;;) {
    uint32_t rptr = 0, rbbm = 0;
    if (readRptr(&rptr) || io_.read32(io_.cookie, kRbbmStatus, &rbbm)) return poison();
    if (rptr == next_ && !(rbbm & 0x7fffffe0u)) return kIOReturnSuccess;
    if (clock->now_us(clock->cookie) - start >= timeout_us) return kIOReturnTimeout;
    if (clock->idle) (void)clock->idle(clock->cookie);
  }
}

uint32_t NativeAdrenoRing::timeline(uint32_t, uint64_t *start, uint64_t *end) {
  if (start) *start = 0;
  if (end) *end = 0;
  return 0;
}

IOReturn NativeAdrenoRing::restart(uint32_t completed) {
  completed_ = completed;
  seqno_ = completed;
  poisoned_ = false;
  return program();
}

IOReturn NativeAdrenoRing::restartSecondary(uint32_t) { return kIOReturnUnsupported; }

IOReturn NativeAdrenoRing::fenceValue(uint32_t *value) {
  if (!value) return kIOReturnBadArgument;
  if (!fence_) return kIOReturnNotReady;
  if (cache_.acquire(cache_.cookie, fence_, fence_bytes_)) return poison();
  *value = fence_[1];
  if (static_cast<int32_t>(*value - completed_) > 0) completed_ = *value;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::progressState(uint32_t out[6]) {
  if (!out) return kIOReturnBadArgument;
  for (int i = 0; i < 6; ++i) out[i] = 0;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::bvProgressState(uint32_t out[5]) {
  if (!out) return kIOReturnBadArgument;
  for (int i = 0; i < 5; ++i) out[i] = 0;
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::busHalt(bool, unsigned) { return kIOReturnSuccess; }

NativeAdrenoRingFence NativeAdrenoRing::wait(uint32_t fence,
                                             const NativeAdrenoRingClock *clock,
                                             uint32_t timeout_us, uint32_t *observed) {
  if (!attached_ || poisoned_) return NativeAdrenoRingFencePoisoned;
  if (!clock || !clock->now_us) return NativeAdrenoRingFenceArgument;
  const uint64_t start = clock->now_us(clock->cookie);
  for (;;) {
    uint32_t done = 0;
    if (fenceValue(&done)) return NativeAdrenoRingFencePoisoned;
    if (observed) *observed = done;
    if (static_cast<int32_t>(done - fence) >= 0) return NativeAdrenoRingFenceComplete;
    if (clock->now_us(clock->cookie) - start >= timeout_us) {
      return NativeAdrenoRingFenceTimeout;
    }
    if (clock->idle) (void)clock->idle(clock->cookie);
  }
}

NativeAdrenoRingFence NativeAdrenoRing::observeFence(uint32_t fence,
                                                     const NativeAdrenoRingClock *clock,
                                                     uint32_t timeout_us,
                                                     uint32_t *observed) {
  return wait(fence, clock, timeout_us, observed);
}

IOReturn NativeAdrenoRing::stallState(uint32_t *out) {
  if (!out) return kIOReturnBadArgument;
  for (uint32_t i = 0; i < NativeAdrenoRingStallWords; ++i) out[i] = 0;
  (void)io_.read32(io_.cookie, kRbbmStatus, &out[0]);
  (void)io_.read32(io_.cookie, kCpHwFault, &out[5]);
  (void)io_.read32(io_.cookie, kCpStatus1, &out[6]);
  (void)io_.read32(io_.cookie, kCpRbRptr, &out[8]);
  (void)io_.read32(io_.cookie, kCpRbWptr, &out[9]);
  return kIOReturnSuccess;
}

IOReturn NativeAdrenoRing::kick() { return writeWptr(next_); }
IOReturn NativeAdrenoRing::drainBus(uint32_t *ack) {
  if (ack) { ack[0] = 0; ack[1] = 0; }
  return kIOReturnSuccess;
}
IOReturn NativeAdrenoRing::ibBefore(uint32_t, uint64_t *, uint32_t *) const {
  return kIOReturnUnsupported;
}
