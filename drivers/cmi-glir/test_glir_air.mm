#import <Foundation/Foundation.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES2/gl.h>
#import <OpenGLES/ES2/glext.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dlfcn.h>
#import <signal.h>
#import <execinfo.h>
#import <unistd.h>
#import <vector>
#import <cstring>
#import <cstdio>

typedef void *(*LLVMContextCreateFn)(void);
typedef void (*LLVMContextDisposeFn)(void *);
typedef void (*LLVMDisposeModuleFn)(void *);
typedef void *(*LLVMWriteBitcodeToMemoryBufferFn)(void *);
typedef const char *(*LLVMGetBufferStartFn)(void *);
typedef size_t (*LLVMGetBufferSizeFn)(void *);
typedef void (*LLVMDisposeMemoryBufferFn)(void *);
typedef void (*OglInitFn)(void);
typedef void *(*OglGenIRFn)(void *llvmCtx, const void *glir, size_t glirLen);
typedef id (*LibWithAirFn)(const void *bytes, size_t length);

static LLVMContextCreateFn pCtxCreate;
static LLVMContextDisposeFn pCtxDispose;
static LLVMDisposeModuleFn pDisposeMod;
static LLVMWriteBitcodeToMemoryBufferFn pWriteBC;
static LLVMGetBufferStartFn pBufStart;
static LLVMGetBufferSizeFn pBufSize;
static LLVMDisposeMemoryBufferFn pBufDispose;
static OglGenIRFn pOglGenIR;
static LibWithAirFn pLibWithAir;
typedef void *(*LLVMInt32TypeInContextFn)(void *);
typedef void *(*LLVMConstIntFn)(void *, unsigned long long, int);
typedef void *(*LLVMMDStringInContextFn)(void *, const char *, unsigned);
typedef void *(*LLVMMDNodeInContextFn)(void *, void **, unsigned);
typedef void (*LLVMAddNamedMetadataOperandFn)(void *, const char *, void *);
typedef unsigned (*LLVMGetNamedMetadataNumOperandsFn)(void *, const char *);
static LLVMInt32TypeInContextFn pI32Ty;
static LLVMConstIntFn pConstInt;
static LLVMMDStringInContextFn pMDStr;
static LLVMMDNodeInContextFn pMDNode;
static LLVMAddNamedMetadataOperandFn pAddMD;
static LLVMGetNamedMetadataNumOperandsFn pGetMDNum;
static bool gInited = false;

static void initGLIR() {
    if (gInited) return;
    gInited = true;
    void *hLLVM = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib", RTLD_NOW);
    void *hGPUC = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libGPUCompiler.dylib", RTLD_NOW);
    void *hGLVM = dlopen("/System/Library/Frameworks/OpenGLES.framework/libGLVMPlugin32023.dylib", RTLD_NOW);
    if (!hGLVM) hGLVM = dlopen("/System/Library/Frameworks/OpenGLES.framework/libGLVMPlugin.dylib", RTLD_NOW);

    pCtxCreate = (LLVMContextCreateFn)dlsym(hLLVM, "LLVMContextCreate");
    pCtxDispose = (LLVMContextDisposeFn)dlsym(hLLVM, "LLVMContextDispose");
    pDisposeMod = (LLVMDisposeModuleFn)dlsym(hLLVM, "LLVMDisposeModule");
    pWriteBC = (LLVMWriteBitcodeToMemoryBufferFn)dlsym(hGPUC, "MTLWriteAIRBitcodeToMemoryBuffer");
    if (!pWriteBC) pWriteBC = (LLVMWriteBitcodeToMemoryBufferFn)dlsym(hLLVM, "LLVMWriteBitcodeToMemoryBuffer");
    pBufStart = (LLVMGetBufferStartFn)dlsym(hLLVM, "LLVMGetBufferStart");
    pBufSize = (LLVMGetBufferSizeFn)dlsym(hLLVM, "LLVMGetBufferSize");
    pBufDispose = (LLVMDisposeMemoryBufferFn)dlsym(hLLVM, "LLVMDisposeMemoryBuffer");

    pI32Ty = (LLVMInt32TypeInContextFn)dlsym(hLLVM, "LLVMInt32TypeInContext");
    pConstInt = (LLVMConstIntFn)dlsym(hLLVM, "LLVMConstInt");
    pMDStr = (LLVMMDStringInContextFn)dlsym(hLLVM, "LLVMMDStringInContext");
    pMDNode = (LLVMMDNodeInContextFn)dlsym(hLLVM, "LLVMMDNodeInContext");
    pAddMD = (LLVMAddNamedMetadataOperandFn)dlsym(hLLVM, "LLVMAddNamedMetadataOperand");
    pGetMDNum = (LLVMGetNamedMetadataNumOperandsFn)dlsym(hLLVM, "LLVMGetNamedMetadataNumOperands");
    auto pOglInit = (OglInitFn)dlsym(hGLVM, "oglCodeGenServiceInitialize");
    pOglGenIR = (OglGenIRFn)dlsym(hGLVM, "oglCodeGenServiceGenerateIR");
    if (pOglInit) pOglInit();

    pLibWithAir = (LibWithAirFn)dlsym(RTLD_DEFAULT, "native_bridge_metal_library_with_air");
    fprintf(stderr, "[GLIR] init: llvm=%p gpuc=%p glvm=%p ctx=%p writeBC=%p genIR=%p libAir=%p\n",
            hLLVM, hGPUC, hGLVM, (void*)pCtxCreate, (void*)pWriteBC, (void*)pOglGenIR, (void*)pLibWithAir);
}

static id compileGLIRToNBFunction(const void *glir, size_t glirLen) {
    initGLIR();
    if (!pCtxCreate || !pWriteBC || !pOglGenIR || !pLibWithAir) return nil;

    void *ctx = pCtxCreate();
    void *mod = pOglGenIR(ctx, glir, glirLen);
    fprintf(stderr, "[GLIR] oglCodeGenServiceGenerateIR -> mod=%p\n", mod);
    if (!mod) { pCtxDispose(ctx); return nil; }

    typedef char *(*PrintModFn)(void *);
    typedef void (*DisposeMsgFn)(char *);
    static bool printed = false;
    if (!printed) {
        printed = true;
        auto pPrint = (PrintModFn)dlsym(RTLD_DEFAULT, "LLVMPrintModuleToString");
        auto pFree = (DisposeMsgFn)dlsym(RTLD_DEFAULT, "LLVMDisposeMessage");
        if (pPrint) { char *ir = pPrint(mod); fprintf(stderr, "=== GLIR LLVM IR ===\n%s\n=== END IR ===\n", ir ? ir : "nil"); if (ir && pFree) pFree(ir); }
    }
    if (pI32Ty && pConstInt && pMDStr && pMDNode && pAddMD) {
        void *i32 = pI32Ty(ctx);
        if (!pGetMDNum || pGetMDNum(mod, "air.version") == 0) {
            void *vals[3] = { pConstInt(i32, 2, 0), pConstInt(i32, 6, 0), pConstInt(i32, 0, 0) };
            pAddMD(mod, "air.version", pMDNode(ctx, vals, 3));
        }
        {
            typedef void *(*GetNmdFn)(void *, const char *, size_t);
            typedef void (*EraseNmdFn)(void *);
            auto pGetNmd = (GetNmdFn)dlsym(RTLD_DEFAULT, "LLVMGetNamedMetadata");
            auto pErase = (EraseNmdFn)dlsym(RTLD_DEFAULT, "_ZN4llvm11NamedMDNode15eraseFromParentEv");
            if (pGetNmd && pErase) {
                void *nmd = pGetNmd(mod, "air.language_version", 20);
                if (nmd) pErase(nmd);
                void *co = pGetNmd(mod, "air.compile_options", 19);
                if (co) pErase(co);
            }
            void *vals[4] = { pMDStr(ctx, "Metal", 5), pConstInt(i32, 2, 0), pConstInt(i32, 4, 0), pConstInt(i32, 0, 0) };
            pAddMD(mod, "air.language_version", pMDNode(ctx, vals, 4));
        }
    }
    void *mb = pWriteBC(mod);
    if (!mb) { pDisposeMod(mod); pCtxDispose(ctx); return nil; }

    const char *start = pBufStart(mb);
    size_t sz = pBufSize(mb);
    fprintf(stderr, "[GLIR] AIR bitcode len=%zu magic=%02x%02x%02x%02x\n",
            sz, (uint8_t)start[0], (uint8_t)start[1], (uint8_t)start[2], (uint8_t)start[3]);

    const char *bcPtr = start; size_t bcLen = sz;
    if (sz >= 20 && (uint8_t)start[0]==0xde && (uint8_t)start[1]==0xc0 && (uint8_t)start[2]==0x17 && (uint8_t)start[3]==0x0b) {
        uint32_t wOff = 0, wSz = 0;
        memcpy(&wOff, start + 8, 4); memcpy(&wSz, start + 12, 4);
        if (wOff + wSz <= sz) { bcPtr = start + wOff; bcLen = wSz; }
        fprintf(stderr, "[GLIR] unwrapped bitcode off=%u len=%u magic=%02x%02x%02x%02x\n",
                wOff, wSz, (uint8_t)bcPtr[0], (uint8_t)bcPtr[1], (uint8_t)bcPtr[2], (uint8_t)bcPtr[3]);
    }
    id lib = pLibWithAir(bcPtr, bcLen);
    if (!lib) {
        typedef const char *(*ErrFn)(void);
        auto efn = (ErrFn)dlsym(RTLD_DEFAULT, "nmb_last_error");
        fprintf(stderr, "[GLIR] nmb_last_error=%s\n", efn ? efn() : "?");
    }
    pBufDispose(mb);
    pDisposeMod(mod);
    pCtxDispose(ctx);

    NSArray<NSString *> *names = lib ? [lib functionNames] : nil;
    fprintf(stderr, "[GLIR] lib=%p names=%s\n", (__bridge void*)lib, names ? [[names description] UTF8String] : "(nil)");
    if (!lib || names.count == 0) return nil;
    id fn = [lib newFunctionWithName:names.firstObject];
    fprintf(stderr, "[GLIR] -> NBFunction %p class=%s type=%lu\n",
            (__bridge void*)fn, fn ? class_getName([fn class]) : "nil", (unsigned long)[fn functionType]);
    return fn;
}

static id maybeConvertFn(id fn) {
    if (!fn) return nil;
    Class nbFnCls = objc_getClass("NBFunction");
    if (nbFnCls && [fn isKindOfClass:nbFnCls]) return fn;
    if ([fn respondsToSelector:@selector(bitcodeData)]) {
        NSData *bc = ((NSData*(*)(id,SEL))objc_msgSend)(fn, @selector(bitcodeData));
        fprintf(stderr, "[GLIR] converting %s bitcodeData len=%lu\n", class_getName([fn class]), (unsigned long)bc.length);
        if (bc.length > 0) {
            id nb = compileGLIRToNBFunction(bc.bytes, bc.length);
            if (nb) return nb;
        }
    }
    return fn;
}

static IMP gOrigRPS1 = nullptr, gOrigRPS2 = nullptr;
static id my_RPS1(id self, SEL _cmd, MTLRenderPipelineDescriptor *desc, NSError **err) {
    if (desc.vertexFunction) desc.vertexFunction = maybeConvertFn(desc.vertexFunction);
    if (desc.fragmentFunction) desc.fragmentFunction = maybeConvertFn(desc.fragmentFunction);
    id r = ((id(*)(id,SEL,id,NSError**))gOrigRPS1)(self, _cmd, desc, err);
    fprintf(stderr, "[GLIR] RPS1 -> %p err=%s\n", (__bridge void*)r, (err && *err) ? [[*err description] UTF8String] : "nil");
    return r;
}
static id my_RPS2(id self, SEL _cmd, MTLRenderPipelineDescriptor *desc, MTLPipelineOption opt, MTLRenderPipelineReflection **refl, NSError **err) {
    if (desc.vertexFunction) desc.vertexFunction = maybeConvertFn(desc.vertexFunction);
    if (desc.fragmentFunction) desc.fragmentFunction = maybeConvertFn(desc.fragmentFunction);
    id r = ((id(*)(id,SEL,id,MTLPipelineOption,id*,NSError**))gOrigRPS2)(self, _cmd, desc, opt, refl, err);
    fprintf(stderr, "[GLIR] RPS2 -> %p err=%s\n", (__bridge void*)r, (err && *err) ? [[*err description] UTF8String] : "nil");
    return r;
}

static void hookSel(Class cls, const char *name, IMP replacement, IMP *origOut) {
    SEL s = sel_registerName(name);
    Method m = class_getInstanceMethod(cls, s);
    if (m) {
        *origOut = method_getImplementation(m);
        class_replaceMethod(cls, s, replacement, method_getTypeEncoding(m));
    }
}

static void crash_h(int sig, siginfo_t *si, void *uc) {
    fprintf(stderr, "[CRASH] sig=%d addr=%p\n", sig, si->si_addr);
    void *bt[32]; int n = backtrace(bt, 32);
    for (int i = 0; i < n; i++) {
        Dl_info di = {};
        dladdr(bt[i], &di);
        fprintf(stderr, "  #%d %p %s +0x%lx (%s)\n", i, bt[i],
                di.dli_fname ? di.dli_fname : "?",
                di.dli_fbase ? (unsigned long)((char*)bt[i] - (char*)di.dli_fbase) : 0UL,
                di.dli_sname ? di.dli_sname : "?");
    }
    fflush(stderr);
    _exit(128 + sig);
}

int main() {
    struct sigaction sa = {}; sa.sa_sigaction = crash_h; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGABRT, &sa, 0);
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        Class cls = [dev class];
        hookSel(cls, "newRenderPipelineStateWithDescriptor:error:", (IMP)my_RPS1, &gOrigRPS1);
        hookSel(cls, "newRenderPipelineStateWithDescriptor:options:reflection:error:", (IMP)my_RPS2, &gOrigRPS2);

        Class nbTex = objc_getClass("NBTexture");
        Protocol *p = objc_getProtocol("MTLTextureImplementation");
        if (nbTex && p) class_addProtocol(nbTex, p);

        EAGLContext *ctx = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
        [EAGLContext setCurrentContext:ctx];

        GLuint fbo, tex;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);

        const char *vs = "attribute vec4 pos; void main(){ gl_Position = pos; }";
        const char *fs = "precision mediump float; void main(){ gl_FragColor = vec4(1.0, 0.25, 0.5, 1.0); }";
        GLuint v = glCreateShader(GL_VERTEX_SHADER); glShaderSource(v, 1, &vs, nullptr); glCompileShader(v);
        GLuint f = glCreateShader(GL_FRAGMENT_SHADER); glShaderSource(f, 1, &fs, nullptr); glCompileShader(f);
        GLuint prog = glCreateProgram(); glAttachShader(prog, v); glAttachShader(prog, f); glLinkProgram(prog);
        glUseProgram(prog);

        glViewport(0, 0, 64, 64);
        glClearColor(0.0, 0.0, 1.0, 1.0);
        glClear(GL_COLOR_BUFFER_BIT);

        float quad[] = {-1,-1, 1,-1, -1,1, 1,1};
        GLint loc = glGetAttribLocation(prog, "pos");
        glEnableVertexAttribArray(loc);
        glVertexAttribPointer(loc, 2, GL_FLOAT, GL_FALSE, 0, quad);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glFinish();

        uint8_t px[4] = {0};
        glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        fprintf(stderr, "[TEST] RESULT pixel(32,32) = RGBA(%u, %u, %u, %u)  (expect 255, 64, 128, 255; clear=0,0,255,255)\n",
                px[0], px[1], px[2], px[3]);
    }
    return 0;
}
