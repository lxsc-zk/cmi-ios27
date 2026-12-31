// libcmi_glir.dylib — Universal OpenGL ES 2.0/3.0 + Metal compatibility shim for NativeAdrenoMetal on CMI iOS 27.3
//
// Universal fixes:
// 1. GLIR -> AIR bitcode translation via Apple's libGLVMPlugin32023.dylib + libLLVM.dylib + libGPUCompiler.dylib.
// 2. Lower unsupported air.mad.* / air.fma.* / air.fast_mad.* / air.fast_fma.* LLVM intrinsics to fmul + fadd.
// 3. Remap OpenGL [-w, +w] clip-space Z to Metal/Vulkan [0, +w] (z' = 0.5 * (z + w)) in air.vertex shaders.
// 4. Convert deferred MTLStoreActionUnknown (4) to MTLStoreActionStore (1) / StoreAndMultisampleResolve (2).
// 5. Emulate GL_TRIANGLE_FAN (private MTLPrimitiveType = 6) via indexed MTLPrimitiveTypeTriangle.
// 6. Implement missing -[NBCommandBuffer presentDrawable:afterMinimumDuration:] forwarding to presentDrawable:.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>
#include <mutex>
#include <vector>

static std::mutex gGlirMu;
static bool gGlirInited = false;
static bool gGlirReady = false;

typedef void *(*LLVMContextCreateFn)(void);
typedef void (*LLVMContextDisposeFn)(void *);
typedef void (*LLVMDisposeModuleFn)(void *);
typedef void *(*LLVMWriteBitcodeToMemoryBufferFn)(void *);
typedef const char *(*LLVMGetBufferStartFn)(void *);
typedef size_t (*LLVMGetBufferSizeFn)(void *);
typedef void (*LLVMDisposeMemoryBufferFn)(void *);
typedef void *(*LLVMInt32TypeInContextFn)(void *);
typedef void *(*LLVMFloatTypeInContextFn)(void *);
typedef void *(*LLVMConstIntFn)(void *, unsigned long long, int);
typedef void *(*LLVMConstRealFn)(void *, double);
typedef void *(*LLVMMDStringInContextFn)(void *, const char *, unsigned);
typedef void *(*LLVMMDNodeInContextFn)(void *, void **, unsigned);
typedef void (*LLVMAddNamedMetadataOperandFn)(void *, const char *, void *);
typedef unsigned (*LLVMGetNamedMetadataNumOperandsFn)(void *, const char *);
typedef void *(*LLVMGetNamedMetadataFn)(void *, const char *, size_t);
typedef void (*EraseNamedMDFn)(void *);
typedef void *(*LLVMTypeOfFn)(void *);
typedef unsigned (*LLVMGetTypeKindFn)(void *);
typedef unsigned (*LLVMGetVectorSizeFn)(void *);
typedef void *(*LLVMGetElementTypeFn)(void *);
typedef unsigned (*LLVMCountStructElementTypesFn)(void *);
typedef void (*LLVMGetStructElementTypesFn)(void *, void **);
typedef void *(*LLVMGetFirstFunctionFn)(void *);
typedef void *(*LLVMGetNextFunctionFn)(void *);
typedef const char *(*LLVMGetValueName2Fn)(void *, size_t *);
typedef void *(*LLVMGetFirstBasicBlockFn)(void *);
typedef void *(*LLVMGetNextBasicBlockFn)(void *);
typedef void *(*LLVMGetFirstInstructionFn)(void *);
typedef void *(*LLVMGetNextInstructionFn)(void *);
typedef void *(*LLVMIsACallInstFn)(void *);
typedef void *(*LLVMIsAReturnInstFn)(void *);
typedef void *(*LLVMGetCalledValueFn)(void *);
typedef void *(*LLVMGetOperandFn)(void *, unsigned);
typedef unsigned (*LLVMGetNumOperandsFn)(void *);
typedef void (*LLVMSetOperandFn)(void *, unsigned, void *);
typedef void *(*LLVMGetFirstUseFn)(void *);
typedef void *(*LLVMCreateBuilderInContextFn)(void *);
typedef void (*LLVMDisposeBuilderFn)(void *);
typedef void (*LLVMPositionBuilderBeforeFn)(void *, void *);
typedef void *(*LLVMBuildFMulFn)(void *, void *, void *, const char *);
typedef void *(*LLVMBuildFAddFn)(void *, void *, void *, const char *);
typedef void *(*LLVMBuildExtractValueFn)(void *, void *, unsigned, const char *);
typedef void *(*LLVMBuildInsertValueFn)(void *, void *, void *, unsigned, const char *);
typedef void *(*LLVMBuildExtractElementFn)(void *, void *, void *, const char *);
typedef void *(*LLVMBuildInsertElementFn)(void *, void *, void *, void *, const char *);
typedef void (*LLVMReplaceAllUsesWithFn)(void *, void *);
typedef void (*LLVMInstructionEraseFromParentFn)(void *);
typedef void (*LLVMDeleteFunctionFn)(void *);

typedef void (*OglInitFn)(void);
typedef void *(*OglGenIRFn)(void *llvmCtx, const void *glir, size_t glirLen);
typedef id (*LibWithAirFn)(const void *bytes, size_t length);

static LLVMContextCreateFn pCtxCreate = nullptr;
static LLVMContextDisposeFn pCtxDispose = nullptr;
static LLVMDisposeModuleFn pModDispose = nullptr;
static LLVMWriteBitcodeToMemoryBufferFn pWriteBC = nullptr;
static LLVMGetBufferStartFn pBufStart = nullptr;
static LLVMGetBufferSizeFn pBufSize = nullptr;
static LLVMDisposeMemoryBufferFn pBufDispose = nullptr;
static LLVMInt32TypeInContextFn pI32Ty = nullptr;
static LLVMFloatTypeInContextFn pF32Ty = nullptr;
static LLVMConstIntFn pConstInt = nullptr;
static LLVMConstRealFn pConstReal = nullptr;
static LLVMMDStringInContextFn pMDStr = nullptr;
static LLVMMDNodeInContextFn pMDNode = nullptr;
static LLVMAddNamedMetadataOperandFn pAddMD = nullptr;
static LLVMGetNamedMetadataNumOperandsFn pGetMDNum = nullptr;
static LLVMGetNamedMetadataFn pGetNmd = nullptr;
static EraseNamedMDFn pEraseNmd = nullptr;
static LLVMTypeOfFn pTypeOf = nullptr;
static LLVMGetTypeKindFn pTypeKind = nullptr;
static LLVMGetVectorSizeFn pVecSize = nullptr;
static LLVMGetElementTypeFn pElemTy = nullptr;
static LLVMCountStructElementTypesFn pStructCount = nullptr;
static LLVMGetStructElementTypesFn pStructElems = nullptr;
static LLVMGetFirstFunctionFn pFirstFn = nullptr;
static LLVMGetNextFunctionFn pNextFn = nullptr;
static LLVMGetValueName2Fn pGetName2 = nullptr;
static LLVMGetFirstBasicBlockFn pFirstBB = nullptr;
static LLVMGetNextBasicBlockFn pNextBB = nullptr;
static LLVMGetFirstInstructionFn pFirstInst = nullptr;
static LLVMGetNextInstructionFn pNextInst = nullptr;
static LLVMIsACallInstFn pIsCall = nullptr;
static LLVMIsAReturnInstFn pIsRet = nullptr;
static LLVMGetCalledValueFn pCalledVal = nullptr;
static LLVMGetOperandFn pGetOp = nullptr;
static LLVMGetNumOperandsFn pNumOps = nullptr;
static LLVMSetOperandFn pSetOp = nullptr;
static LLVMGetFirstUseFn pFirstUse = nullptr;
static LLVMCreateBuilderInContextFn pCreateBuilder = nullptr;
static LLVMDisposeBuilderFn pDisposeBuilder = nullptr;
static LLVMPositionBuilderBeforeFn pPosBefore = nullptr;
static LLVMBuildFMulFn pBuildFMul = nullptr;
static LLVMBuildFAddFn pBuildFAdd = nullptr;
static LLVMBuildExtractValueFn pBuildEV = nullptr;
static LLVMBuildInsertValueFn pBuildIV = nullptr;
static LLVMBuildExtractElementFn pBuildEE = nullptr;
static LLVMBuildInsertElementFn pBuildIE = nullptr;
static LLVMReplaceAllUsesWithFn pRAUW = nullptr;
static LLVMInstructionEraseFromParentFn pEraseInst = nullptr;
static LLVMDeleteFunctionFn pDeleteFn = nullptr;

static OglGenIRFn pOglGenIR = nullptr;
static LibWithAirFn pLibWithAir = nullptr;

static IMP gOrigRPS1 = nullptr;
static IMP gOrigRPS2 = nullptr;
static IMP gOrigCPS1 = nullptr;
static IMP gOrigCPS2 = nullptr;
static IMP gOrigRCE = nullptr;
static IMP gOrigDrawPrim = nullptr;

static void initGlirLocked() {
    if (gGlirInited) return;
    gGlirInited = true;

    void *hLLVM = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib", RTLD_NOW);
    void *hGPUC = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libGPUCompiler.dylib", RTLD_NOW);
    void *hGLVM = dlopen("/System/Library/Frameworks/OpenGLES.framework/libGLVMPlugin32023.dylib", RTLD_NOW);
    if (!hGLVM) hGLVM = dlopen("/System/Library/Frameworks/OpenGLES.framework/libGLVMPlugin.dylib", RTLD_NOW);
    if (!hLLVM || !hGLVM) return;

    pCtxCreate = (LLVMContextCreateFn)dlsym(hLLVM, "LLVMContextCreate");
    pCtxDispose = (LLVMContextDisposeFn)dlsym(hLLVM, "LLVMContextDispose");
    pModDispose = (LLVMDisposeModuleFn)dlsym(hLLVM, "LLVMDisposeModule");
    pWriteBC = hGPUC ? (LLVMWriteBitcodeToMemoryBufferFn)dlsym(hGPUC, "MTLWriteAIRBitcodeToMemoryBuffer") : nullptr;
    if (!pWriteBC) pWriteBC = (LLVMWriteBitcodeToMemoryBufferFn)dlsym(hLLVM, "LLVMWriteBitcodeToMemoryBuffer");
    pBufStart = (LLVMGetBufferStartFn)dlsym(hLLVM, "LLVMGetBufferStart");
    pBufSize = (LLVMGetBufferSizeFn)dlsym(hLLVM, "LLVMGetBufferSize");
    pBufDispose = (LLVMDisposeMemoryBufferFn)dlsym(hLLVM, "LLVMDisposeMemoryBuffer");

    pI32Ty = (LLVMInt32TypeInContextFn)dlsym(hLLVM, "LLVMInt32TypeInContext");
    pF32Ty = (LLVMFloatTypeInContextFn)dlsym(hLLVM, "LLVMFloatTypeInContext");
    pConstInt = (LLVMConstIntFn)dlsym(hLLVM, "LLVMConstInt");
    pConstReal = (LLVMConstRealFn)dlsym(hLLVM, "LLVMConstReal");
    pMDStr = (LLVMMDStringInContextFn)dlsym(hLLVM, "LLVMMDStringInContext");
    pMDNode = (LLVMMDNodeInContextFn)dlsym(hLLVM, "LLVMMDNodeInContext");
    pAddMD = (LLVMAddNamedMetadataOperandFn)dlsym(hLLVM, "LLVMAddNamedMetadataOperand");
    pGetMDNum = (LLVMGetNamedMetadataNumOperandsFn)dlsym(hLLVM, "LLVMGetNamedMetadataNumOperands");
    pGetNmd = (LLVMGetNamedMetadataFn)dlsym(hLLVM, "LLVMGetNamedMetadata");
    pEraseNmd = (EraseNamedMDFn)dlsym(hLLVM, "_ZN4llvm11NamedMDNode15eraseFromParentEv");

    pTypeOf = (LLVMTypeOfFn)dlsym(hLLVM, "LLVMTypeOf");
    pTypeKind = (LLVMGetTypeKindFn)dlsym(hLLVM, "LLVMGetTypeKind");
    pVecSize = (LLVMGetVectorSizeFn)dlsym(hLLVM, "LLVMGetVectorSize");
    pElemTy = (LLVMGetElementTypeFn)dlsym(hLLVM, "LLVMGetElementType");
    pStructCount = (LLVMCountStructElementTypesFn)dlsym(hLLVM, "LLVMCountStructElementTypes");
    pStructElems = (LLVMGetStructElementTypesFn)dlsym(hLLVM, "LLVMGetStructElementTypes");
    pFirstFn = (LLVMGetFirstFunctionFn)dlsym(hLLVM, "LLVMGetFirstFunction");
    pNextFn = (LLVMGetNextFunctionFn)dlsym(hLLVM, "LLVMGetNextFunction");
    pGetName2 = (LLVMGetValueName2Fn)dlsym(hLLVM, "LLVMGetValueName2");
    pFirstBB = (LLVMGetFirstBasicBlockFn)dlsym(hLLVM, "LLVMGetFirstBasicBlock");
    pNextBB = (LLVMGetNextBasicBlockFn)dlsym(hLLVM, "LLVMGetNextBasicBlock");
    pFirstInst = (LLVMGetFirstInstructionFn)dlsym(hLLVM, "LLVMGetFirstInstruction");
    pNextInst = (LLVMGetNextInstructionFn)dlsym(hLLVM, "LLVMGetNextInstruction");
    pIsCall = (LLVMIsACallInstFn)dlsym(hLLVM, "LLVMIsACallInst");
    pIsRet = (LLVMIsAReturnInstFn)dlsym(hLLVM, "LLVMIsAReturnInst");
    pCalledVal = (LLVMGetCalledValueFn)dlsym(hLLVM, "LLVMGetCalledValue");
    pGetOp = (LLVMGetOperandFn)dlsym(hLLVM, "LLVMGetOperand");
    pNumOps = (LLVMGetNumOperandsFn)dlsym(hLLVM, "LLVMGetNumOperands");
    pSetOp = (LLVMSetOperandFn)dlsym(hLLVM, "LLVMSetOperand");
    pFirstUse = (LLVMGetFirstUseFn)dlsym(hLLVM, "LLVMGetFirstUse");
    pCreateBuilder = (LLVMCreateBuilderInContextFn)dlsym(hLLVM, "LLVMCreateBuilderInContext");
    pDisposeBuilder = (LLVMDisposeBuilderFn)dlsym(hLLVM, "LLVMDisposeBuilder");
    pPosBefore = (LLVMPositionBuilderBeforeFn)dlsym(hLLVM, "LLVMPositionBuilderBefore");
    pBuildFMul = (LLVMBuildFMulFn)dlsym(hLLVM, "LLVMBuildFMul");
    pBuildFAdd = (LLVMBuildFAddFn)dlsym(hLLVM, "LLVMBuildFAdd");
    pBuildEV = (LLVMBuildExtractValueFn)dlsym(hLLVM, "LLVMBuildExtractValue");
    pBuildIV = (LLVMBuildInsertValueFn)dlsym(hLLVM, "LLVMBuildInsertValue");
    pBuildEE = (LLVMBuildExtractElementFn)dlsym(hLLVM, "LLVMBuildExtractElement");
    pBuildIE = (LLVMBuildInsertElementFn)dlsym(hLLVM, "LLVMBuildInsertElement");
    pRAUW = (LLVMReplaceAllUsesWithFn)dlsym(hLLVM, "LLVMReplaceAllUsesWith");
    pEraseInst = (LLVMInstructionEraseFromParentFn)dlsym(hLLVM, "LLVMInstructionEraseFromParent");
    pDeleteFn = (LLVMDeleteFunctionFn)dlsym(hLLVM, "LLVMDeleteFunction");

    auto pOglInit = (OglInitFn)dlsym(hGLVM, "oglCodeGenServiceInitialize");
    pOglGenIR = (OglGenIRFn)dlsym(hGLVM, "oglCodeGenServiceGenerateIR");
    pLibWithAir = (LibWithAirFn)dlsym(RTLD_DEFAULT, "native_bridge_metal_library_with_air");

    if (pCtxCreate && pCtxDispose && pModDispose && pWriteBC && pBufStart && pBufSize &&
        pBufDispose && pOglGenIR && pLibWithAir) {
        if (pOglInit) pOglInit();
        gGlirReady = true;
    }
}

static bool isMadOrFmaIntrinsic(const char *name, size_t len) {
    if (!name || len < 8) return false;
    return (strncmp(name, "air.mad.", 8) == 0 ||
            strncmp(name, "air.fma.", 8) == 0 ||
            strncmp(name, "air.fast_mad.", 13) == 0 ||
            strncmp(name, "air.fast_fma.", 13) == 0);
}

static void lowerUnsupportedAirIntrinsics(void *ctx, void *mod) {
    if (!pFirstFn || !pNextFn || !pGetName2 || !pFirstBB || !pNextBB ||
        !pFirstInst || !pNextInst || !pIsCall || !pCalledVal || !pGetOp ||
        !pNumOps || !pCreateBuilder || !pDisposeBuilder || !pPosBefore ||
        !pBuildFMul || !pBuildFAdd || !pRAUW || !pEraseInst) {
        return;
    }
    void *builder = pCreateBuilder(ctx);
    if (!builder) return;

    std::vector<void *> deadDecls;
    for (void *fn = pFirstFn(mod); fn; fn = pNextFn(fn)) {
        size_t flen = 0;
        const char *fname = pGetName2(fn, &flen);
        if (isMadOrFmaIntrinsic(fname, flen)) {
            deadDecls.push_back(fn);
            continue;
        }
        for (void *bb = pFirstBB(fn); bb; bb = pNextBB(bb)) {
            void *inst = pFirstInst(bb);
            while (inst) {
                void *next = pNextInst(inst);
                if (pIsCall(inst)) {
                    void *callee = pCalledVal(inst);
                    if (callee) {
                        size_t clen = 0;
                        const char *cname = pGetName2(callee, &clen);
                        if (isMadOrFmaIntrinsic(cname, clen) && pNumOps(inst) >= 4) {
                            void *a = pGetOp(inst, 0);
                            void *b = pGetOp(inst, 1);
                            void *c = pGetOp(inst, 2);
                            pPosBefore(builder, inst);
                            void *mul = pBuildFMul(builder, a, b, "mad_mul");
                            void *add = pBuildFAdd(builder, mul, c, "mad_add");
                            pRAUW(inst, add);
                            pEraseInst(inst);
                        }
                    }
                }
                inst = next;
            }
        }
    }
    pDisposeBuilder(builder);
    if (pDeleteFn && pFirstUse) {
        for (void *fn : deadDecls) {
            if (!pFirstUse(fn)) pDeleteFn(fn);
        }
    }
}

static void remapVertexDepthToZeroOne(void *ctx, void *mod) {
    if (!pGetMDNum || pGetMDNum(mod, "air.vertex") == 0) return;
    if (!pFirstFn || !pNextFn || !pGetName2 || !pFirstBB || !pNextBB ||
        !pFirstInst || !pNextInst || !pIsRet || !pGetOp || !pNumOps || !pSetOp ||
        !pTypeOf || !pTypeKind || !pVecSize || !pElemTy || !pStructCount || !pStructElems ||
        !pI32Ty || !pF32Ty || !pConstInt || !pConstReal ||
        !pCreateBuilder || !pDisposeBuilder || !pPosBefore ||
        !pBuildEV || !pBuildIV || !pBuildEE || !pBuildIE || !pBuildFMul || !pBuildFAdd) {
        return;
    }

    void *builder = pCreateBuilder(ctx);
    if (!builder) return;
    void *i32Ty = pI32Ty(ctx);
    void *f32Ty = pF32Ty(ctx);
    void *c2 = pConstInt(i32Ty, 2, 0);
    void *c3 = pConstInt(i32Ty, 3, 0);
    void *half = pConstReal(f32Ty, 0.5);

    for (void *fn = pFirstFn(mod); fn; fn = pNextFn(fn)) {
        if (!pFirstBB(fn)) continue;
        for (void *bb = pFirstBB(fn); bb; bb = pNextBB(bb)) {
            for (void *inst = pFirstInst(bb); inst; inst = pNextInst(inst)) {
                if (!pIsRet(inst) || pNumOps(inst) < 1) continue;
                void *retVal = pGetOp(inst, 0);
                void *retTy = pTypeOf(retVal);
                unsigned tk = pTypeKind(retTy);
                if (tk == 13 && pVecSize(retTy) == 4 && pTypeKind(pElemTy(retTy)) == 2) {
                    pPosBefore(builder, inst);
                    void *z = pBuildEE(builder, retVal, c2, "gl_z");
                    void *w = pBuildEE(builder, retVal, c3, "gl_w");
                    void *zpw = pBuildFAdd(builder, z, w, "gl_zpw");
                    void *zm = pBuildFMul(builder, zpw, half, "mtl_z");
                    void *nv = pBuildIE(builder, retVal, zm, c2, "mtl_pos");
                    pSetOp(inst, 0, nv);
                } else if (tk == 10) {
                    unsigned n = pStructCount(retTy);
                    if (n > 0 && n <= 64) {
                        std::vector<void *> elems(n);
                        pStructElems(retTy, elems.data());
                        for (unsigned idx = 0; idx < n; idx++) {
                            if (pTypeKind(elems[idx]) == 13 && pVecSize(elems[idx]) == 4 &&
                                pTypeKind(pElemTy(elems[idx])) == 2) {
                                pPosBefore(builder, inst);
                                void *pos = pBuildEV(builder, retVal, idx, "gl_pos");
                                void *z = pBuildEE(builder, pos, c2, "gl_z");
                                void *w = pBuildEE(builder, pos, c3, "gl_w");
                                void *zpw = pBuildFAdd(builder, z, w, "gl_zpw");
                                void *zm = pBuildFMul(builder, zpw, half, "mtl_z");
                                void *npos = pBuildIE(builder, pos, zm, c2, "mtl_pos");
                                void *nret = pBuildIV(builder, retVal, npos, idx, "mtl_ret");
                                pSetOp(inst, 0, nret);
                                break;
                            }
                        }
                    }
                }
            }
        }
    }
    pDisposeBuilder(builder);
}

static id<MTLFunction> compileGlirToNBFunction(const void *glir, size_t glirLen) {
    std::lock_guard<std::mutex> lk(gGlirMu);
    initGlirLocked();
    if (!gGlirReady) return nil;

    void *ctx = pCtxCreate();
    if (!ctx) return nil;
    void *mod = pOglGenIR(ctx, glir, glirLen);
    if (!mod) {
        pCtxDispose(ctx);
        return nil;
    }

    if (pI32Ty && pConstInt && pMDStr && pMDNode && pAddMD) {
        void *i32 = pI32Ty(ctx);
        if (!pGetMDNum || pGetMDNum(mod, "air.version") == 0) {
            void *vals[3] = { pConstInt(i32, 2, 0), pConstInt(i32, 6, 0), pConstInt(i32, 0, 0) };
            pAddMD(mod, "air.version", pMDNode(ctx, vals, 3));
        }
        if (pGetNmd && pEraseNmd) {
            void *nmd = pGetNmd(mod, "air.language_version", 20);
            if (nmd) pEraseNmd(nmd);
            void *co = pGetNmd(mod, "air.compile_options", 19);
            if (co) pEraseNmd(co);
        }
        void *vals[4] = { pMDStr(ctx, "Metal", 5), pConstInt(i32, 2, 0), pConstInt(i32, 4, 0), pConstInt(i32, 0, 0) };
        pAddMD(mod, "air.language_version", pMDNode(ctx, vals, 4));
    }

    lowerUnsupportedAirIntrinsics(ctx, mod);
    remapVertexDepthToZeroOne(ctx, mod);

    void *mb = pWriteBC(mod);
    if (!mb) {
        pModDispose(mod);
        pCtxDispose(ctx);
        return nil;
    }

    const char *start = pBufStart(mb);
    size_t sz = pBufSize(mb);
    const char *bcPtr = start;
    size_t bcLen = sz;
    if (sz >= 20 && (uint8_t)start[0] == 0xde && (uint8_t)start[1] == 0xc0 &&
        (uint8_t)start[2] == 0x17 && (uint8_t)start[3] == 0x0b) {
        uint32_t wOff = 0, wSz = 0;
        memcpy(&wOff, start + 8, 4);
        memcpy(&wSz, start + 12, 4);
        if (wOff + wSz <= sz && wSz > 0) {
            bcPtr = start + wOff;
            bcLen = wSz;
        }
    }

    id<MTLLibrary> lib = pLibWithAir(bcPtr, bcLen);
    pBufDispose(mb);
    pModDispose(mod);
    pCtxDispose(ctx);

    NSArray<NSString *> *names = lib ? [lib functionNames] : nil;
    if (!lib || names.count == 0) return nil;
    return [lib newFunctionWithName:names.firstObject];
}

static id<MTLFunction> maybeConvertGlirFn(id<MTLFunction> fn) {
    if (!fn) return nil;
    static Class sNbFnCls = objc_getClass("NBFunction");
    if (sNbFnCls && [fn isKindOfClass:sNbFnCls]) return fn;

    static const char kCachedFnKey = 0;
    id<MTLFunction> cached = objc_getAssociatedObject(fn, &kCachedFnKey);
    if (cached) return cached;

    if ([fn respondsToSelector:@selector(bitcodeData)]) {
        NSData *bc = ((NSData *(*)(id, SEL))objc_msgSend)(fn, @selector(bitcodeData));
        if (bc.length > 0) {
            id<MTLFunction> nb = compileGlirToNBFunction(bc.bytes, bc.length);
            if (nb) {
                objc_setAssociatedObject(fn, &kCachedFnKey, nb, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                return nb;
            }
        }
    }
    return fn;
}

static char kFanIdxBufKey;
static constexpr NSUInteger kMaxFanTris = 1024;

static id<MTLBuffer> getTriangleFanIndexBuffer(id<MTLDevice> dev) {
    if (!dev) return nil;
    id<MTLBuffer> buf = objc_getAssociatedObject(dev, &kFanIdxBufKey);
    if (buf) return buf;
    std::vector<uint16_t> idx(kMaxFanTris * 3);
    for (uint16_t i = 0; i < kMaxFanTris; i++) {
        idx[i * 3 + 0] = 0;
        idx[i * 3 + 1] = i + 1;
        idx[i * 3 + 2] = i + 2;
    }
    buf = [dev newBufferWithBytes:idx.data() length:idx.size() * sizeof(uint16_t) options:MTLResourceStorageModeShared];
    if (buf) {
        objc_setAssociatedObject(dev, &kFanIdxBufKey, buf, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return buf;
}

static void hook_drawPrim(id self, SEL _cmd, MTLPrimitiveType t, NSUInteger s, NSUInteger n, NSUInteger ic, NSUInteger bi) {
    if ((NSUInteger)t == 6 && n >= 3) {
        NSUInteger tris = n - 2;
        if (tris > kMaxFanTris) tris = kMaxFanTris;
        id<MTLDevice> dev = [self respondsToSelector:@selector(device)] ? ((id<MTLDevice>(*)(id, SEL))objc_msgSend)(self, @selector(device)) : nil;
        id<MTLBuffer> idxBuf = getTriangleFanIndexBuffer(dev);
        if (idxBuf) {
            [(id<MTLRenderCommandEncoder>)self drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                                          indexCount:tris * 3
                                                           indexType:MTLIndexTypeUInt16
                                                         indexBuffer:idxBuf
                                                   indexBufferOffset:0
                                                       instanceCount:ic
                                                          baseVertex:(NSInteger)s
                                                        baseInstance:bi];
            return;
        }
    }
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger, NSUInteger))gOrigDrawPrim)(self, _cmd, t, s, n, ic, bi);
}

static id hook_RCE(id self, SEL _cmd, MTLRenderPassDescriptor *rpd) {
    if (rpd) {
        for (NSUInteger i = 0; i < 8; i++) {
            MTLRenderPassColorAttachmentDescriptor *ca = rpd.colorAttachments[i];
            if (ca && ca.texture && ca.storeAction == MTLStoreActionUnknown) {
                ca.storeAction = ca.resolveTexture ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionStore;
            }
        }
        MTLRenderPassDepthAttachmentDescriptor *da = rpd.depthAttachment;
        if (da && da.texture && da.storeAction == MTLStoreActionUnknown) {
            da.storeAction = da.resolveTexture ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionStore;
        }
        MTLRenderPassStencilAttachmentDescriptor *sa = rpd.stencilAttachment;
        if (sa && sa.texture && sa.storeAction == MTLStoreActionUnknown) {
            sa.storeAction = sa.resolveTexture ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionStore;
        }
    }
    return ((id (*)(id, SEL, id))gOrigRCE)(self, _cmd, rpd);
}

static void impl_presentDrawableAfterMinDur(id self, SEL _cmd, id drawable, double duration) {
    if (!drawable) return;
    ((void (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("presentDrawable:"), drawable);
}

static id hook_RPS1(id self, SEL _cmd, MTLRenderPipelineDescriptor *d, NSError **err) {
    if (d) {
        if (d.vertexFunction) d.vertexFunction = maybeConvertGlirFn(d.vertexFunction);
        if (d.fragmentFunction) d.fragmentFunction = maybeConvertGlirFn(d.fragmentFunction);
    }
    return ((id (*)(id, SEL, id, NSError **))gOrigRPS1)(self, _cmd, d, err);
}

static id hook_RPS2(id self, SEL _cmd, MTLRenderPipelineDescriptor *d, MTLPipelineOption opt,
                    MTLRenderPipelineReflection **refl, NSError **err) {
    if (d) {
        if (d.vertexFunction) d.vertexFunction = maybeConvertGlirFn(d.vertexFunction);
        if (d.fragmentFunction) d.fragmentFunction = maybeConvertGlirFn(d.fragmentFunction);
    }
    return ((id (*)(id, SEL, id, MTLPipelineOption, id *, NSError **))gOrigRPS2)(self, _cmd, d, opt, refl, err);
}

static id hook_CPS1(id self, SEL _cmd, id<MTLFunction> fn, MTLPipelineOption opt,
                    MTLComputePipelineReflection **refl, NSError **err) {
    if (fn) fn = maybeConvertGlirFn(fn);
    return ((id (*)(id, SEL, id, MTLPipelineOption, id *, NSError **))gOrigCPS1)(self, _cmd, fn, opt, refl, err);
}

static id hook_CPS2(id self, SEL _cmd, MTLComputePipelineDescriptor *d, MTLPipelineOption opt,
                    MTLComputePipelineReflection **refl, NSError **err) {
    if (d && d.computeFunction) d.computeFunction = maybeConvertGlirFn(d.computeFunction);
    return ((id (*)(id, SEL, id, MTLPipelineOption, id *, NSError **))gOrigCPS2)(self, _cmd, d, opt, refl, err);
}

static void hookMethod(Class cls, const char *selName, IMP replacement, IMP *origOut) {
    if (!cls) return;
    SEL s = sel_registerName(selName);
    Method m = class_getInstanceMethod(cls, s);
    if (!m) return;
    IMP cur = method_getImplementation(m);
    if (cur == replacement) return;
    if (origOut && !*origOut) *origOut = cur;
    method_setImplementation(m, replacement);
}

@interface CMIGlirLoader : NSObject
@end

@implementation CMIGlirLoader
+ (void)load {
    Class nbDevMethods = objc_getClass("NBDeviceMethods");
    if (nbDevMethods) {
        hookMethod(nbDevMethods, "newRenderPipelineStateWithDescriptor:error:", (IMP)hook_RPS1, &gOrigRPS1);
        hookMethod(nbDevMethods, "newRenderPipelineStateWithDescriptor:options:reflection:error:", (IMP)hook_RPS2, &gOrigRPS2);
        hookMethod(nbDevMethods, "newComputePipelineStateWithFunction:options:reflection:error:", (IMP)hook_CPS1, &gOrigCPS1);
        hookMethod(nbDevMethods, "newComputePipelineStateWithDescriptor:options:reflection:error:", (IMP)hook_CPS2, &gOrigCPS2);
    }
    Class nbDev = objc_getClass("NativeBridgeMetalDevice");
    if (nbDev) {
        hookMethod(nbDev, "newRenderPipelineStateWithDescriptor:error:", (IMP)hook_RPS1, &gOrigRPS1);
        hookMethod(nbDev, "newRenderPipelineStateWithDescriptor:options:reflection:error:", (IMP)hook_RPS2, &gOrigRPS2);
        hookMethod(nbDev, "newComputePipelineStateWithFunction:options:reflection:error:", (IMP)hook_CPS1, &gOrigCPS1);
        hookMethod(nbDev, "newComputePipelineStateWithDescriptor:options:reflection:error:", (IMP)hook_CPS2, &gOrigCPS2);
    }
    Class nbCB = objc_getClass("NBCommandBuffer");
    if (nbCB) {
        hookMethod(nbCB, "renderCommandEncoderWithDescriptor:", (IMP)hook_RCE, &gOrigRCE);
        SEL selPD = sel_registerName("presentDrawable:afterMinimumDuration:");
        if (!class_getInstanceMethod(nbCB, selPD)) {
            class_addMethod(nbCB, selPD, (IMP)impl_presentDrawableAfterMinDur, "v32@0:8@16d24");
        }
    }
    Class nbEnc = objc_getClass("NBRenderEncoder");
    if (nbEnc) {
        hookMethod(nbEnc, "drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:", (IMP)hook_drawPrim, &gOrigDrawPrim);
    }
    Class nbTex = objc_getClass("NBTexture");
    Protocol *texImpl = objc_getProtocol("MTLTextureImplementation");
    if (nbTex && texImpl) class_addProtocol(nbTex, texImpl);
}
@end
