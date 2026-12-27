// Deferred encoding (DM_NVN_ENC_THREAD=1; included by nvn_mtl.m only): the replay's Metal encoding runs on a worker thread while the submit thread goes on translating.
// About 40% of the submit thread's time was spent inside Metal itself: encoder creation, draw calls, state setters and argument table writes (Breath of the Wild: about 2.7 of 6.5 ms a frame).
// With this switch the replay talks to stand-ins for the main command buffer, its encoders and the argument tables it rewrites per draw. Each call becomes a variable-length record in a 64-bit word stream (objects retained);
// records go to the encode thread in blocks, and the encode thread makes the same calls in the same order on the real objects. Commits of the main command buffer and of upload batches, and
// event signals, are records too, so the queue sees work in exactly the order it did before. The submit thread waits for the encode thread to finish (rec_drain) at the end of each submission
// and before anything that waits for the GPU or uses another queue, so nothing outside the submission can tell the difference.
// Everything else the replay creates (textures, views, pipelines, buffers, residency) stays on the submit thread: device calls, safe from any thread. Queue commits take the residency lock,
// since the submit thread may be adding to the set at the same time.
// A selector the stand-ins do not implement stops the host with its name (forwardingTargetForSelector), so a missing one cannot silently drop work.

// ---------- Copy queue: large uniform shadows (ubp_get) are filled by a worker thread ----------
// A shadow is the bytes of a uniform range as the GPU will read them at that point of the submission (nvn_mtl.m ubp_get): memory, or the previous shadow of the range, with the inline
// updates queued since laid over it. Breath of the Wild makes about 440 a frame, 14 MB of copies, a tenth of the submit thread's time. The submit thread queues the copies in order and
// goes on; one worker makes them in the same order (a shadow may start from the previous one). The GPU reads shadows only after its command buffer is committed, and every commit first
// waits for the copies queued before it (ubc_wait, from the encode thread when Metal encoding is deferred); a CPU read of a shadow waits for its own copies. DM_NVN_UB_COPY_THREAD=0
// copies on the submit thread as before
typedef struct { void *d; const void *s; size_t n; } ubc_op;
enum { UBC_N = 8192 };
static ubc_op g_ubc[UBC_N];
static _Atomic uint64_t g_ubc_head, g_ubc_done;   // ops queued / made (monotonic)
static _Atomic int g_ubc_sleeping;
static pthread_mutex_t g_ubc_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_ubc_cv = PTHREAD_COND_INITIALIZER;
static int ubc_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_NVN_UB_COPY_THREAD"); v = !(e && !strcmp(e, "0")); } return v; }
static void *ubc_thread(void *arg) {
    (void)arg; pthread_setname_np("dm-ub-copy"); pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (uint64_t t = 0;;) {
        uint64_t h = atomic_load_explicit(&g_ubc_head, memory_order_acquire);
        if (t == h) {
            for (int spin = 0; spin < 2000 && t == h; spin++) h = atomic_load_explicit(&g_ubc_head, memory_order_acquire);   // a submission queues copies in bursts: stay awake a moment
            if (t == h) { pthread_mutex_lock(&g_ubc_mu); atomic_store(&g_ubc_sleeping, 1);
                while ((h = atomic_load_explicit(&g_ubc_head, memory_order_acquire)) == t) pthread_cond_wait(&g_ubc_cv, &g_ubc_mu);
                atomic_store(&g_ubc_sleeping, 0); pthread_mutex_unlock(&g_ubc_mu); }
        }
        for (; t < h; t++) { const ubc_op *o = &g_ubc[t % UBC_N]; memcpy(o->d, o->s, o->n); }
        atomic_store_explicit(&g_ubc_done, t, memory_order_release);
    }
    return NULL;
}
// Wait until the first seq ops are made
static void ubc_wait(uint64_t seq) {
    if (atomic_load_explicit(&g_ubc_done, memory_order_acquire) >= seq) return;
    uint64_t w0 = ws_t0();
    while (atomic_load_explicit(&g_ubc_done, memory_order_acquire) < seq) {
        if (atomic_load(&g_ubc_sleeping)) { pthread_mutex_lock(&g_ubc_mu); pthread_cond_signal(&g_ubc_cv); pthread_mutex_unlock(&g_ubc_mu); }
        __builtin_arm_yield();
    }
    if (ws_on()) ws_put(WS_UBC, w0, 1);
}
static inline uint64_t ubc_head(void) { return atomic_load_explicit(&g_ubc_head, memory_order_relaxed); }
// Queue a copy (submit thread only); returns the count of ops that must be made for it to be done
static uint64_t ubc_push(void *d, const void *s, size_t n) {
    static int started;
    if (!started) { pthread_t th; if (pthread_create(&th, NULL, ubc_thread, NULL)) MDIE("cannot start the uniform copy thread"); pthread_detach(th); started = 1; }
    uint64_t h = atomic_load_explicit(&g_ubc_head, memory_order_relaxed);
    if (h - atomic_load_explicit(&g_ubc_done, memory_order_acquire) >= UBC_N) ubc_wait(h - UBC_N + 1);
    g_ubc[h % UBC_N] = (ubc_op){d, s, n};
    atomic_store_explicit(&g_ubc_head, h + 1, memory_order_release);
    if (atomic_load(&g_ubc_sleeping)) { pthread_mutex_lock(&g_ubc_mu); pthread_cond_signal(&g_ubc_cv); pthread_mutex_unlock(&g_ubc_mu); }
    return h + 1;
}

enum {
    RO_CB_NEW, RO_CB_BEGIN, RO_CB_END, RO_COMMIT, RO_COMMIT_REAL, RO_SIGNAL,
    RO_RE_BEGIN, RO_CE_BEGIN, RO_END,
    RO_BAR_QUEUE, RO_BAR_AFTER_STAGES, RO_BAR_ENCODER,
    RO_R_TABLE, RO_R_PSO, RO_R_DSS, RO_R_VIEWPORT, RO_R_SCISSOR, RO_R_CULL, RO_R_WINDING, RO_R_FILL, RO_R_BIAS, RO_R_CLIP, RO_R_SREF, RO_R_BLEND, RO_R_VIS, RO_R_AMP, RO_R_CMAP,
    RO_R_DRAW, RO_R_DRAW_INST, RO_R_DRAW_IND, RO_R_DRAW_IDX, RO_R_DRAW_IDX_IND, RO_R_MESH, RO_R_STORE_C, RO_R_STORE_D, RO_R_STORE_S,
    RO_C_TABLE, RO_C_PSO, RO_C_DISPATCH, RO_C_DISPATCH_IND, RO_C_COPY_BB, RO_C_COPY_BT, RO_C_COPY_BT_OPT, RO_C_COPY_TB, RO_C_COPY_TB_OPT, RO_C_COPY_TT, RO_C_FILL,
    RO_T_ADDR, RO_T_TEX, RO_T_SAMP,
    RO_LABEL, RO_R_TS, RO_C_TS,   // diagnostics: DM_NVN_ENC_LABEL, DM_NVN_GPUPROF
    RO_NOTE,   // a[0] an _Atomic uint64_t, a[1] a value: the encode thread has made every call before this one (rec_note_wait)
};
// Variable-length 64-bit word record stream (1 header word + nargs payload words per record):
// hot records (RO_T_ADDR = 32 B, RO_R_PSO/RO_R_DSS = 16 B, RO_R_DRAW = 32 B, RO_END = 8 B) shrink 4x-16x vs fixed 128 B slots,
// keeping each 64 KiB block L1/L2-resident and cutting replay -> dm-encode memory traffic by ~5x.
// Header word layout: bits 0..15 = op, bits 16..31 = nobj (first nobj payload words are CF-retained objects), bits 32..63 = nargs.
enum { REC_BLK_WORDS = 8192 };
typedef struct rec_blk { struct rec_blk *next; uint32_t n; uint64_t w[REC_BLK_WORDS]; } rec_blk;
_Static_assert(sizeof(MTLViewport) == 48, "MTLViewport fits in 6 uint64_t words");
_Static_assert(sizeof(MTLScissorRect) == 32, "MTLScissorRect fits in 4 uint64_t words");

// On by default on iOS: Breath of the Wild on an iPhone 17 Pro Max (handheld, the Great Plateau) took about 8 ms of submit thread per frame without it and 3.3–4.5 ms with it
static int g_rec = -1;
static inline int rec_on(void) {
    if (__builtin_expect(g_rec >= 0, 1)) return g_rec;
    const char *e = getenv("DM_NVN_ENC_THREAD");
#if TARGET_OS_IPHONE
    g_rec = !e || atoi(e) > 0;
#else
    g_rec = e ? atoi(e) > 0 : DM_GAME_ENC_THREAD;   // the profile's enc_thread: Need for Speed: Hot Pursuit Remastered waits on its fence each frame, so encoding on its thread took its 60 fps frame from 18.1 to 16.7 ms
#endif
    if (g_rec) MLOG("Metal encoding runs on its own thread (DM_NVN_ENC_THREAD=0 turns it off)");
    return g_rec;
}
static pthread_mutex_t g_rb_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rb_work = PTHREAD_COND_INITIALIZER, g_rb_idle = PTHREAD_COND_INITIALIZER;
static rec_blk *g_rb_cur, *g_rb_head, *g_rb_tail, *g_rb_free;   // the submit thread's open block; blocks waiting for the encode thread; empty blocks
static int g_rb_busy, g_rb_started, g_rb_sleeping;              // the encode thread is working through a block; the thread exists; it waits for work

static inline uint64_t rec_obj(__unsafe_unretained id o) { return o ? (uint64_t)(uintptr_t)CFBridgingRetain(o) : 0; }
static inline id rec_id(uint64_t v) { return (__bridge id)(void *)(uintptr_t)v; }
static inline uint64_t rec_f(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float rec_fv(uint64_t v) { uint32_t u = (uint32_t)v; float f; memcpy(&f, &u, 4); return f; }

static pthread_mutex_t g_note_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_note_cv = PTHREAD_COND_INITIALIZER;
// Wait until the encode thread has passed a RO_NOTE of at least v on p (only the encode thread's progress through what is queued, never the GPU)
static void rec_note_wait(_Atomic uint64_t *p, uint64_t v) {
    if (atomic_load(p) >= v) return;
    pthread_mutex_lock(&g_note_mu); while (atomic_load(p) < v) pthread_cond_wait(&g_note_cv, &g_note_mu); pthread_mutex_unlock(&g_note_mu);
}

// ---------- The encode thread ----------
static id g_rx_cb, g_rx_enc;   // the encode thread's real command buffer and open encoder
// Encode-thread-only IMP dispatch cache for the hottest Metal 4 selectors (keyed by concrete class so validation wrappers work unchanged).
static Class g_rx_at_cls, g_rx_re_cls;
static void (*g_rx_at_addr_fn)(__unsafe_unretained id, SEL, uint64_t, NSUInteger);
static void (*g_rx_re_pso_fn)(__unsafe_unretained id, SEL, __unsafe_unretained id);
static void (*g_rx_re_dss_fn)(__unsafe_unretained id, SEL, __unsafe_unretained id);
static void (*g_rx_re_draw_idx_fn)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, uint64_t, NSUInteger, NSUInteger, NSInteger, NSUInteger);
static void (*g_rx_re_draw_inst_fn)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger, NSUInteger);
static void (*g_rx_re_draw_fn)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger);
static __attribute__((noinline, cold)) void rx_at_imp_init(__unsafe_unretained id tbl) {
    Class cls = object_getClass(tbl);
    g_rx_at_addr_fn = (void (*)(__unsafe_unretained id, SEL, uint64_t, NSUInteger))[tbl methodForSelector:@selector(setAddress:atIndex:)];
    g_rx_at_cls = cls;
}
static __attribute__((noinline, cold)) void rx_re_imp_init(__unsafe_unretained id enc) {
    Class cls = object_getClass(enc);
    g_rx_re_pso_fn = (void (*)(__unsafe_unretained id, SEL, __unsafe_unretained id))[enc methodForSelector:@selector(setRenderPipelineState:)];
    g_rx_re_dss_fn = (void (*)(__unsafe_unretained id, SEL, __unsafe_unretained id))[enc methodForSelector:@selector(setDepthStencilState:)];
    g_rx_re_draw_idx_fn = (void (*)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, uint64_t, NSUInteger, NSUInteger, NSInteger, NSUInteger))[enc methodForSelector:@selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferLength:instanceCount:baseVertex:baseInstance:)];
    g_rx_re_draw_inst_fn = (void (*)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger, NSUInteger))[enc methodForSelector:@selector(drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:)];
    g_rx_re_draw_fn = (void (*)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger))[enc methodForSelector:@selector(drawPrimitives:vertexStart:vertexCount:)];
    g_rx_re_cls = cls;
}
static void rec_exec(uint32_t op, uint32_t nobj, const uint64_t *a) {
    __unsafe_unretained id e = g_rx_enc;
    switch (op) {
    case RO_CB_NEW: g_rx_cb = [g_dev newCommandBuffer]; break;
    case RO_CB_BEGIN: [(id<MTL4CommandBuffer>)g_rx_cb beginCommandBufferWithAllocator:rec_id(a[0])]; break;
    case RO_CB_END: [(id<MTL4CommandBuffer>)g_rx_cb endCommandBuffer]; break;
    case RO_COMMIT: case RO_COMMIT_REAL: {
        if (op == RO_COMMIT) ubc_wait(a[1]);   // the uniform shadows this command buffer reads
        id<MTL4CommandBuffer> buffers[] = {op == RO_COMMIT ? g_rx_cb : rec_id(a[1])}; MTL4CommitOptions *o = rec_id(a[0]);
        pthread_mutex_lock(&g_res_mu);
        if (o) [g_q4 commit:buffers count:1 options:o]; else [g_q4 commit:buffers count:1];
        pthread_mutex_unlock(&g_res_mu);
        if (op == RO_COMMIT) g_rx_cb = nil;
        break; }
    case RO_SIGNAL: [g_q4 signalEvent:rec_id(a[0]) value:a[1]]; break;
    case RO_RE_BEGIN:
        g_rx_enc = [(id<MTL4CommandBuffer>)g_rx_cb renderCommandEncoderWithDescriptor:rec_id(a[0])];
        if (__builtin_expect(g_rx_enc && object_getClass(g_rx_enc) != g_rx_re_cls, 0)) rx_re_imp_init(g_rx_enc);
        break;
    case RO_CE_BEGIN: g_rx_enc = [(id<MTL4CommandBuffer>)g_rx_cb computeCommandEncoder]; break;
    case RO_END: [(id<MTL4CommandEncoder>)e endEncoding]; g_rx_enc = nil; break;
    case RO_BAR_QUEUE: [(id<MTL4CommandEncoder>)e barrierAfterQueueStages:a[0] beforeStages:a[1] visibilityOptions:a[2]]; break;
    case RO_BAR_AFTER_STAGES: [(id<MTL4CommandEncoder>)e barrierAfterStages:a[0] beforeQueueStages:a[1] visibilityOptions:a[2]]; break;
    case RO_BAR_ENCODER: [(id<MTL4CommandEncoder>)e barrierAfterEncoderStages:a[0] beforeEncoderStages:a[1] visibilityOptions:a[2]]; break;
    case RO_R_TABLE: [(id<MTL4RenderCommandEncoder>)e setArgumentTable:rec_id(a[0]) atStages:a[1]]; break;
    case RO_R_PSO: if (__builtin_expect(e != nil, 1)) g_rx_re_pso_fn(e, @selector(setRenderPipelineState:), rec_id(a[0])); break;
    case RO_R_DSS: if (__builtin_expect(e != nil, 1)) g_rx_re_dss_fn(e, @selector(setDepthStencilState:), rec_id(a[0])); break;
    case RO_R_VIEWPORT: { MTLViewport v; memcpy(&v, a, sizeof v); [(id<MTL4RenderCommandEncoder>)e setViewport:v]; break; }
    case RO_R_SCISSOR: { MTLScissorRect s; memcpy(&s, a, sizeof s); [(id<MTL4RenderCommandEncoder>)e setScissorRect:s]; break; }
    case RO_R_CULL: [(id<MTL4RenderCommandEncoder>)e setCullMode:a[0]]; break;
    case RO_R_WINDING: [(id<MTL4RenderCommandEncoder>)e setFrontFacingWinding:a[0]]; break;
    case RO_R_FILL: [(id<MTL4RenderCommandEncoder>)e setTriangleFillMode:a[0]]; break;
    case RO_R_BIAS: [(id<MTL4RenderCommandEncoder>)e setDepthBias:rec_fv(a[0]) slopeScale:rec_fv(a[1]) clamp:rec_fv(a[2])]; break;
    case RO_R_CLIP: [(id<MTL4RenderCommandEncoder>)e setDepthClipMode:a[0]]; break;
    case RO_R_SREF: [(id<MTL4RenderCommandEncoder>)e setStencilReferenceValue:(uint32_t)a[0]]; break;
    case RO_R_BLEND: [(id<MTL4RenderCommandEncoder>)e setBlendColorRed:rec_fv(a[0]) green:rec_fv(a[1]) blue:rec_fv(a[2]) alpha:rec_fv(a[3])]; break;
    case RO_R_VIS: [(id<MTL4RenderCommandEncoder>)e setVisibilityResultMode:a[0] offset:a[1]]; break;
    case RO_R_AMP: { MTLVertexAmplificationViewMapping m = {(uint32_t)a[1], (uint32_t)a[2]}; [(id<MTL4RenderCommandEncoder>)e setVertexAmplificationCount:a[0] viewMappings:a[0] ? &m : NULL]; break; }   // count 0 or 1 (slice-merged passes)
    case RO_R_CMAP: [(id<MTL4RenderCommandEncoder>)e setColorAttachmentMap:(__bridge MTLLogicalToPhysicalColorAttachmentMap *)(void *)(uintptr_t)a[0]]; break;   // one of nvn_mtl.m's g_fsp_map / g_fsm_map, kept for the process
    case RO_R_DRAW: if (__builtin_expect(e != nil, 1)) g_rx_re_draw_fn(e, @selector(drawPrimitives:vertexStart:vertexCount:), a[0], a[1], a[2]); break;
    case RO_R_DRAW_INST: if (__builtin_expect(e != nil, 1)) g_rx_re_draw_inst_fn(e, @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:), a[0], a[1], a[2], a[3], a[4]); break;
    case RO_R_DRAW_IND: [(id<MTL4RenderCommandEncoder>)e drawPrimitives:a[0] indirectBuffer:a[1]]; break;
    case RO_R_DRAW_IDX: if (__builtin_expect(e != nil, 1)) g_rx_re_draw_idx_fn(e, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferLength:instanceCount:baseVertex:baseInstance:), a[0], a[1], a[2], a[3], a[4], a[5], (NSInteger)a[6], a[7]); break;
    case RO_R_DRAW_IDX_IND: [(id<MTL4RenderCommandEncoder>)e drawIndexedPrimitives:a[0] indexType:a[1] indexBuffer:a[2] indexBufferLength:a[3] indirectBuffer:a[4]]; break;
    case RO_R_MESH: [(id<MTL4RenderCommandEncoder>)e drawMeshThreadgroups:MTLSizeMake(a[0], 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(a[1], 1, 1)]; break;
    case RO_R_STORE_C: [(id<MTL4RenderCommandEncoder>)e setColorStoreAction:a[0] atIndex:a[1]]; break;
    case RO_R_STORE_D: [(id<MTL4RenderCommandEncoder>)e setDepthStoreAction:a[0]]; break;
    case RO_R_STORE_S: [(id<MTL4RenderCommandEncoder>)e setStencilStoreAction:a[0]]; break;
    case RO_C_TABLE: [(id<MTL4ComputeCommandEncoder>)e setArgumentTable:rec_id(a[0])]; break;
    case RO_C_PSO: [(id<MTL4ComputeCommandEncoder>)e setComputePipelineState:rec_id(a[0])]; break;
    case RO_C_DISPATCH: [(id<MTL4ComputeCommandEncoder>)e dispatchThreadgroups:MTLSizeMake(a[0], a[1], a[2]) threadsPerThreadgroup:MTLSizeMake(a[3], a[4], a[5])]; break;
    case RO_C_DISPATCH_IND: [(id<MTL4ComputeCommandEncoder>)e dispatchThreadgroupsWithIndirectBuffer:a[0] threadsPerThreadgroup:MTLSizeMake(a[1], a[2], a[3])]; break;
    case RO_C_COPY_BB: [(id<MTL4ComputeCommandEncoder>)e copyFromBuffer:rec_id(a[0]) sourceOffset:a[2] toBuffer:rec_id(a[1]) destinationOffset:a[3] size:a[4]]; break;
    case RO_C_COPY_BT: [(id<MTL4ComputeCommandEncoder>)e copyFromBuffer:rec_id(a[0]) sourceOffset:a[2] sourceBytesPerRow:a[3] sourceBytesPerImage:a[4] sourceSize:MTLSizeMake(a[5], a[6], a[7])
                           toTexture:rec_id(a[1]) destinationSlice:a[8] destinationLevel:a[9] destinationOrigin:MTLOriginMake(a[10], a[11], a[12])]; break;
    case RO_C_COPY_BT_OPT: [(id<MTL4ComputeCommandEncoder>)e copyFromBuffer:rec_id(a[0]) sourceOffset:a[2] sourceBytesPerRow:a[3] sourceBytesPerImage:a[4] sourceSize:MTLSizeMake(a[5], a[6], a[7])
                           toTexture:rec_id(a[1]) destinationSlice:a[8] destinationLevel:a[9] destinationOrigin:MTLOriginMake(a[10], a[11], a[12]) options:a[13]]; break;
    case RO_C_COPY_TB: [(id<MTL4ComputeCommandEncoder>)e copyFromTexture:rec_id(a[0]) sourceSlice:a[2] sourceLevel:a[3] sourceOrigin:MTLOriginMake(a[4], a[5], a[6]) sourceSize:MTLSizeMake(a[7], a[8], a[9])
                           toBuffer:rec_id(a[1]) destinationOffset:a[10] destinationBytesPerRow:a[11] destinationBytesPerImage:a[12]]; break;
    case RO_C_COPY_TB_OPT: [(id<MTL4ComputeCommandEncoder>)e copyFromTexture:rec_id(a[0]) sourceSlice:a[2] sourceLevel:a[3] sourceOrigin:MTLOriginMake(a[4], a[5], a[6]) sourceSize:MTLSizeMake(a[7], a[8], a[9])
                           toBuffer:rec_id(a[1]) destinationOffset:a[10] destinationBytesPerRow:a[11] destinationBytesPerImage:a[12] options:a[13]]; break;
    case RO_C_COPY_TT: [(id<MTL4ComputeCommandEncoder>)e copyFromTexture:rec_id(a[0]) sourceSlice:a[2] sourceLevel:a[3] sourceOrigin:MTLOriginMake(a[4], a[5], a[6]) sourceSize:MTLSizeMake(a[7], a[8], a[9])
                           toTexture:rec_id(a[1]) destinationSlice:a[10] destinationLevel:a[11] destinationOrigin:MTLOriginMake(a[12], a[13], a[14])]; break;
    case RO_C_FILL: [(id<MTL4ComputeCommandEncoder>)e fillBuffer:rec_id(a[0]) range:NSMakeRange(a[1], a[2]) value:(uint8_t)a[3]]; break;
    case RO_T_ADDR: {
        __unsafe_unretained id tbl = rec_id(a[0]);
        if (__builtin_expect(tbl != nil, 1)) {
            if (__builtin_expect(object_getClass(tbl) != g_rx_at_cls, 0)) rx_at_imp_init(tbl);
            g_rx_at_addr_fn(tbl, @selector(setAddress:atIndex:), a[1], a[2]);
        }
        break; }
    case RO_T_TEX: [(id<MTL4ArgumentTable>)rec_id(a[0]) setTexture:(MTLResourceID){a[1]} atIndex:a[2]]; break;
    case RO_T_SAMP: [(id<MTL4ArgumentTable>)rec_id(a[0]) setSamplerState:(MTLResourceID){a[1]} atIndex:a[2]]; break;
    case RO_LABEL: [(id<MTL4CommandEncoder>)e setLabel:rec_id(a[0])]; break;
    case RO_R_TS: [(id<MTL4RenderCommandEncoder>)e writeTimestampWithGranularity:a[1] afterStage:a[2] intoHeap:rec_id(a[0]) atIndex:a[3]]; break;
    case RO_C_TS: [(id<MTL4ComputeCommandEncoder>)e writeTimestampWithGranularity:a[1] intoHeap:rec_id(a[0]) atIndex:a[2]]; break;
    case RO_NOTE: { _Atomic uint64_t *p = (_Atomic uint64_t *)(uintptr_t)a[0]; pthread_mutex_lock(&g_note_mu); if (a[1] > atomic_load(p)) atomic_store(p, a[1]); pthread_cond_broadcast(&g_note_cv); pthread_mutex_unlock(&g_note_mu); break; }
    default: MDIE("deferred encoding: unknown record %u", op);
    }
    if (__builtin_expect(nobj != 0, 0)) {
        for (uint32_t i = 0; i < nobj; i++) if (a[i]) CFRelease((CFTypeRef)(uintptr_t)a[i]);
    }
}
static void *rec_thread(void *arg) {
    (void)arg; pthread_setname_np("dm-encode");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;) {
        pthread_mutex_lock(&g_rb_mu);
        while (!g_rb_head) { g_rb_sleeping = 1; pthread_cond_wait(&g_rb_work, &g_rb_mu); g_rb_sleeping = 0; }
        rec_blk *b = g_rb_head; g_rb_head = b->next; if (!g_rb_head) g_rb_tail = NULL; g_rb_busy = 1;
        pthread_mutex_unlock(&g_rb_mu);
        @autoreleasepool {
            const uint64_t *p = b->w, *end = b->w + b->n;
            while (p < end) {
                uint64_t hdr = *p++;
                uint32_t op = (uint32_t)(hdr & 0xffffu), nobj = (uint32_t)((hdr >> 16) & 0xffffu), nargs = (uint32_t)(hdr >> 32);
                rec_exec(op, nobj, p);
                p += nargs;
            }
        }
        pthread_mutex_lock(&g_rb_mu);
        b->n = 0; b->next = g_rb_free; g_rb_free = b; g_rb_busy = 0;
        if (!g_rb_head) pthread_cond_broadcast(&g_rb_idle);
        pthread_mutex_unlock(&g_rb_mu);
    }
    return NULL;
}

// ---------- The submit thread's side ----------
static void rec_publish(void) {
    if (!g_rb_cur || !g_rb_cur->n) return;
    pthread_mutex_lock(&g_rb_mu);
    g_rb_cur->next = NULL; if (g_rb_tail) g_rb_tail->next = g_rb_cur; else g_rb_head = g_rb_cur; g_rb_tail = g_rb_cur; g_rb_cur = NULL;
    if (g_rb_sleeping) pthread_cond_signal(&g_rb_work);
    pthread_mutex_unlock(&g_rb_mu);
}
static __attribute__((noinline, cold)) uint64_t *rec_put_slow(uint32_t op, uint32_t nobj, uint32_t nargs) {
    uint32_t need = 1u + nargs;
    if (g_rb_cur && g_rb_cur->n + need > REC_BLK_WORDS) rec_publish();
    if (!g_rb_cur) {
        pthread_mutex_lock(&g_rb_mu);
        if (!g_rb_started) { pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 1 << 20);
            if (pthread_create(&th, &at, rec_thread, NULL)) MDIE("deferred encoding: cannot start the encode thread"); pthread_attr_destroy(&at); g_rb_started = 1; }
        g_rb_cur = g_rb_free; if (g_rb_cur) g_rb_free = g_rb_cur->next;
        pthread_mutex_unlock(&g_rb_mu);
        if (!g_rb_cur) { g_rb_cur = malloc(sizeof *g_rb_cur); if (!g_rb_cur) MDIE("deferred encoding: out of memory"); }
        g_rb_cur->n = 0;
    }
    uint64_t *p = &g_rb_cur->w[g_rb_cur->n];
    g_rb_cur->n += need;
    *p = (uint64_t)op | ((uint64_t)nobj << 16) | ((uint64_t)nargs << 32);
    return p + 1;
}
static inline __attribute__((always_inline)) uint64_t *rec_putn(uint32_t op, uint32_t nobj, uint32_t nargs) {
    rec_blk *b = g_rb_cur;
    uint32_t need = 1u + nargs;
    if (__builtin_expect(b && b->n + need <= REC_BLK_WORDS, 1)) {
        uint64_t *p = &b->w[b->n];
        b->n += need;
        *p = (uint64_t)op | ((uint64_t)nobj << 16) | ((uint64_t)nargs << 32);
        return p + 1;
    }
    return rec_put_slow(op, nobj, nargs);
}
// Hand over what is recorded and wait until the encode thread has made every call
static void rec_drain(void) {
    if (!g_rb_started) return;
    rec_publish();
    uint64_t w0 = ws_t0(); int blocked = 0;
    pthread_mutex_lock(&g_rb_mu);
    while (g_rb_head || g_rb_busy) { blocked = 1; pthread_cond_wait(&g_rb_idle, &g_rb_mu); }
    pthread_mutex_unlock(&g_rb_mu);
    if (ws_on()) ws_put(WS_DRAIN, w0, blocked);
}
// A block of records from another thread than the submit thread (the present snapshot's copy): it goes in one piece behind every block published so far. Everything the game
// submitted before it presents is published by then (a submission publishes its records before it returns), so the block runs after the frame's work, and the presenting thread
// does not wait for the encode thread
static rec_blk *rec_own_begin(void) {
    pthread_mutex_lock(&g_rb_mu); rec_blk *b = g_rb_free; if (b) g_rb_free = b->next; pthread_mutex_unlock(&g_rb_mu);
    if (!b) { b = malloc(sizeof *b); if (!b) MDIE("deferred encoding: out of memory"); }
    b->n = 0; return b;
}
static uint64_t *rec_own_putn(rec_blk *b, uint32_t op, uint32_t nobj, uint32_t nargs) {
    uint32_t need = 1u + nargs;
    if (b->n + need > REC_BLK_WORDS) MDIE("deferred encoding: an own block is full");
    uint64_t *p = &b->w[b->n]; b->n += need;
    *p = (uint64_t)op | ((uint64_t)nobj << 16) | ((uint64_t)nargs << 32);
    return p + 1;
}
static void rec_own_push(rec_blk *b) {
    pthread_mutex_lock(&g_rb_mu);
    b->next = NULL; if (g_rb_tail) g_rb_tail->next = b; else g_rb_head = b; g_rb_tail = b;
    if (g_rb_sleeping) pthread_cond_signal(&g_rb_work);
    pthread_mutex_unlock(&g_rb_mu);
}
static __attribute__((noreturn)) void rec_missing(id o, SEL s) { MDIE("deferred encoding: %s has no stand-in for -%s (DM_NVN_ENC_THREAD=0 runs without it)", object_getClassName(o), sel_getName(s)); }

// Argument tables: every stand-in is made once and kept for good (rec_table), so the real table is passed without a retain
@interface DmRecTable : NSObject { @public id real; } @end
static inline __attribute__((always_inline)) void rec_table_op(uint32_t op, __unsafe_unretained id t, uint64_t v, NSUInteger i) { uint64_t *a = rec_putn(op, 0, 3); a[0] = (uint64_t)(uintptr_t)(__bridge void *)((DmRecTable *)t)->real; a[1] = v; a[2] = i; }
@implementation DmRecTable
- (void)setAddress:(uint64_t)gpu atIndex:(NSUInteger)i { rec_table_op(RO_T_ADDR, self, gpu, i); }
- (void)setTexture:(MTLResourceID)t atIndex:(NSUInteger)i { rec_table_op(RO_T_TEX, self, t._impl, i); }
- (void)setSamplerState:(MTLResourceID)t atIndex:(NSUInteger)i { rec_table_op(RO_T_SAMP, self, t._impl, i); }
- (id)forwardingTargetForSelector:(SEL)s { rec_missing(self, s); }
@end
static inline id rec_table_real(__unsafe_unretained id t) { return [t isKindOfClass:[DmRecTable class]] ? ((DmRecTable *)t)->real : t; }

@interface DmRecEnc : NSObject @end
@implementation DmRecEnc
- (BOOL)conformsToProtocol:(Protocol *)p { return p == @protocol(MTL4CommandEncoder) || p == @protocol(MTL4RenderCommandEncoder) || p == @protocol(MTL4ComputeCommandEncoder) || [super conformsToProtocol:p]; }
- (id)forwardingTargetForSelector:(SEL)s { rec_missing(self, s); }
- (void)endEncoding { rec_putn(RO_END, 0, 0); }
- (void)barrierAfterQueueStages:(MTLStages)a beforeStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v { uint64_t *q = rec_putn(RO_BAR_QUEUE, 0, 3); q[0] = a; q[1] = b; q[2] = v; }
- (void)barrierAfterStages:(MTLStages)a beforeQueueStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v { uint64_t *q = rec_putn(RO_BAR_AFTER_STAGES, 0, 3); q[0] = a; q[1] = b; q[2] = v; }
- (void)barrierAfterEncoderStages:(MTLStages)a beforeEncoderStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v { uint64_t *q = rec_putn(RO_BAR_ENCODER, 0, 3); q[0] = a; q[1] = b; q[2] = v; }
// Render
- (void)setArgumentTable:(id)t atStages:(MTLRenderStages)s { id x = rec_table_real(t); int keep = x != t; uint64_t *q = rec_putn(RO_R_TABLE, !keep, 2); q[0] = keep ? (uint64_t)(uintptr_t)(__bridge void *)x : rec_obj(x); q[1] = s; }
- (void)setRenderPipelineState:(id)p { rec_putn(RO_R_PSO, 1, 1)[0] = rec_obj(p); }
- (void)setDepthStencilState:(id)s { rec_putn(RO_R_DSS, 1, 1)[0] = rec_obj(s); }
- (void)setViewport:(MTLViewport)v { memcpy(rec_putn(RO_R_VIEWPORT, 0, 6), &v, sizeof v); }
- (void)setScissorRect:(MTLScissorRect)s { memcpy(rec_putn(RO_R_SCISSOR, 0, 4), &s, sizeof s); }
- (void)setCullMode:(MTLCullMode)m { rec_putn(RO_R_CULL, 0, 1)[0] = m; }
- (void)setFrontFacingWinding:(MTLWinding)w { rec_putn(RO_R_WINDING, 0, 1)[0] = w; }
- (void)setTriangleFillMode:(MTLTriangleFillMode)m { rec_putn(RO_R_FILL, 0, 1)[0] = m; }
- (void)setDepthBias:(float)u slopeScale:(float)s clamp:(float)c { uint64_t *q = rec_putn(RO_R_BIAS, 0, 3); q[0] = rec_f(u); q[1] = rec_f(s); q[2] = rec_f(c); }
- (void)setDepthClipMode:(MTLDepthClipMode)m { rec_putn(RO_R_CLIP, 0, 1)[0] = m; }
- (void)setStencilReferenceValue:(uint32_t)v { rec_putn(RO_R_SREF, 0, 1)[0] = v; }
- (void)setBlendColorRed:(float)r_ green:(float)g blue:(float)b alpha:(float)a { uint64_t *q = rec_putn(RO_R_BLEND, 0, 4); q[0] = rec_f(r_); q[1] = rec_f(g); q[2] = rec_f(b); q[3] = rec_f(a); }
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)m offset:(NSUInteger)o { uint64_t *q = rec_putn(RO_R_VIS, 0, 2); q[0] = m; q[1] = o; }
- (void)setVertexAmplificationCount:(NSUInteger)n viewMappings:(const MTLVertexAmplificationViewMapping *)m { uint64_t *q = rec_putn(RO_R_AMP, 0, 3); q[0] = n; q[1] = n && m ? m[0].viewportArrayIndexOffset : 0; q[2] = n && m ? m[0].renderTargetArrayIndexOffset : 0; }
- (void)setColorAttachmentMap:(MTLLogicalToPhysicalColorAttachmentMap *)m { rec_putn(RO_R_CMAP, 0, 1)[0] = (uint64_t)(uintptr_t)(__bridge void *)m; }
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)v vertexCount:(NSUInteger)n { uint64_t *q = rec_putn(RO_R_DRAW, 0, 3); q[0] = p; q[1] = v; q[2] = n; }
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)v vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {
    uint64_t *q = rec_putn(RO_R_DRAW_INST, 0, 5); q[0] = p; q[1] = v; q[2] = n; q[3] = i; q[4] = b; }
- (void)drawPrimitives:(MTLPrimitiveType)p indirectBuffer:(uint64_t)g { uint64_t *q = rec_putn(RO_R_DRAW_IND, 0, 2); q[0] = p; q[1] = g; }
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t indexBuffer:(uint64_t)g indexBufferLength:(NSUInteger)len instanceCount:(NSUInteger)i baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    uint64_t *q = rec_putn(RO_R_DRAW_IDX, 0, 8); q[0] = p; q[1] = n; q[2] = t; q[3] = g; q[4] = len; q[5] = i; q[6] = (uint64_t)bv; q[7] = bi; }
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexType:(MTLIndexType)t indexBuffer:(uint64_t)g indexBufferLength:(NSUInteger)len indirectBuffer:(uint64_t)ind {
    uint64_t *q = rec_putn(RO_R_DRAW_IDX_IND, 0, 5); q[0] = p; q[1] = t; q[2] = g; q[3] = len; q[4] = ind; }
- (void)drawMeshThreadgroups:(MTLSize)g threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m { (void)o; uint64_t *q = rec_putn(RO_R_MESH, 0, 2); q[0] = g.width; q[1] = m.width; }
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i { uint64_t *q = rec_putn(RO_R_STORE_C, 0, 2); q[0] = a; q[1] = i; }
- (void)setDepthStoreAction:(MTLStoreAction)a { rec_putn(RO_R_STORE_D, 0, 1)[0] = a; }
- (void)setStencilStoreAction:(MTLStoreAction)a { rec_putn(RO_R_STORE_S, 0, 1)[0] = a; }
// Compute and copies (Metal 4 copies are on the compute encoder)
- (void)setArgumentTable:(id)t { id x = rec_table_real(t); int keep = x != t; rec_putn(RO_C_TABLE, !keep, 1)[0] = keep ? (uint64_t)(uintptr_t)(__bridge void *)x : rec_obj(x); }
- (void)setComputePipelineState:(id)p { rec_putn(RO_C_PSO, 1, 1)[0] = rec_obj(p); }
- (void)dispatchThreadgroups:(MTLSize)n threadsPerThreadgroup:(MTLSize)t { uint64_t *q = rec_putn(RO_C_DISPATCH, 0, 6); q[0] = n.width; q[1] = n.height; q[2] = n.depth; q[3] = t.width; q[4] = t.height; q[5] = t.depth; }
- (void)dispatchThreadgroupsWithIndirectBuffer:(uint64_t)g threadsPerThreadgroup:(MTLSize)t { uint64_t *q = rec_putn(RO_C_DISPATCH_IND, 0, 4); q[0] = g; q[1] = t.width; q[2] = t.height; q[3] = t.depth; }
- (void)copyFromBuffer:(id)s sourceOffset:(NSUInteger)so toBuffer:(id)d destinationOffset:(NSUInteger)doff size:(NSUInteger)n {
    uint64_t *q = rec_putn(RO_C_COPY_BB, 2, 5); q[0] = rec_obj(s); q[1] = rec_obj(d); q[2] = so; q[3] = doff; q[4] = n; }
- (void)copyFromBuffer:(id)s sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)row sourceBytesPerImage:(NSUInteger)img sourceSize:(MTLSize)z toTexture:(id)d destinationSlice:(NSUInteger)sl destinationLevel:(NSUInteger)lv destinationOrigin:(MTLOrigin)o {
    uint64_t *q = rec_putn(RO_C_COPY_BT, 2, 13); q[0] = rec_obj(s); q[1] = rec_obj(d); q[2] = so; q[3] = row; q[4] = img; q[5] = z.width; q[6] = z.height; q[7] = z.depth;
    q[8] = sl; q[9] = lv; q[10] = o.x; q[11] = o.y; q[12] = o.z; }
- (void)copyFromBuffer:(id)s sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)row sourceBytesPerImage:(NSUInteger)img sourceSize:(MTLSize)z toTexture:(id)d destinationSlice:(NSUInteger)sl destinationLevel:(NSUInteger)lv destinationOrigin:(MTLOrigin)o options:(MTLBlitOption)opt {
    uint64_t *q = rec_putn(RO_C_COPY_BT_OPT, 2, 14); q[0] = rec_obj(s); q[1] = rec_obj(d); q[2] = so; q[3] = row; q[4] = img; q[5] = z.width; q[6] = z.height; q[7] = z.depth;
    q[8] = sl; q[9] = lv; q[10] = o.x; q[11] = o.y; q[12] = o.z; q[13] = opt; }
- (void)copyFromTexture:(id)s sourceSlice:(NSUInteger)sl sourceLevel:(NSUInteger)lv sourceOrigin:(MTLOrigin)o sourceSize:(MTLSize)z toBuffer:(id)d destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)row destinationBytesPerImage:(NSUInteger)img {
    uint64_t *q = rec_putn(RO_C_COPY_TB, 2, 13); q[0] = rec_obj(s); q[1] = rec_obj(d); q[2] = sl; q[3] = lv; q[4] = o.x; q[5] = o.y; q[6] = o.z; q[7] = z.width; q[8] = z.height; q[9] = z.depth;
    q[10] = doff; q[11] = row; q[12] = img; }
- (void)copyFromTexture:(id)s sourceSlice:(NSUInteger)sl sourceLevel:(NSUInteger)lv sourceOrigin:(MTLOrigin)o sourceSize:(MTLSize)z toBuffer:(id)d destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)row destinationBytesPerImage:(NSUInteger)img options:(MTLBlitOption)opt {
    uint64_t *q = rec_putn(RO_C_COPY_TB_OPT, 2, 14); q[0] = rec_obj(s); q[1] = rec_obj(d); q[2] = sl; q[3] = lv; q[4] = o.x; q[5] = o.y; q[6] = o.z; q[7] = z.width; q[8] = z.height; q[9] = z.depth;
    q[10] = doff; q[11] = row; q[12] = img; q[13] = opt; }
- (void)copyFromTexture:(id)s sourceSlice:(NSUInteger)sl sourceLevel:(NSUInteger)lv sourceOrigin:(MTLOrigin)o sourceSize:(MTLSize)z toTexture:(id)d destinationSlice:(NSUInteger)dsl destinationLevel:(NSUInteger)dlv destinationOrigin:(MTLOrigin)dorg {
    uint64_t *q = rec_putn(RO_C_COPY_TT, 2, 15); q[0] = rec_obj(s); q[1] = rec_obj(d); q[2] = sl; q[3] = lv; q[4] = o.x; q[5] = o.y; q[6] = o.z; q[7] = z.width; q[8] = z.height; q[9] = z.depth;
    q[10] = dsl; q[11] = dlv; q[12] = dorg.x; q[13] = dorg.y; q[14] = dorg.z; }
- (void)fillBuffer:(id)b range:(NSRange)rg value:(uint8_t)v { uint64_t *q = rec_putn(RO_C_FILL, 1, 4); q[0] = rec_obj(b); q[1] = rg.location; q[2] = rg.length; q[3] = v; }
// Diagnostics: encoder labels (DM_NVN_ENC_LABEL) and timestamps into a counter heap (DM_NVN_GPUPROF); the render form names a stage, the compute form none
- (void)setLabel:(NSString *)l { rec_putn(RO_LABEL, 1, 1)[0] = rec_obj(l); }
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)g afterStage:(MTLRenderStages)st intoHeap:(id)h atIndex:(NSUInteger)i { uint64_t *q = rec_putn(RO_R_TS, 1, 4); q[0] = rec_obj(h); q[1] = g; q[2] = st; q[3] = i; }
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)g intoHeap:(id)h atIndex:(NSUInteger)i { uint64_t *q = rec_putn(RO_C_TS, 1, 3); q[0] = rec_obj(h); q[1] = g; q[2] = i; }
@end

// DmRecEnc and DmRecCB carry no instance state: reuse immortal singletons instead of allocating/autoreleasing on every pass and command buffer.
static DmRecEnc *g_rec_enc_singleton;

@interface DmRecCB : NSObject @end
@implementation DmRecCB
- (id)forwardingTargetForSelector:(SEL)s { rec_missing(self, s); }
- (void)beginCommandBufferWithAllocator:(id)a { rec_putn(RO_CB_BEGIN, 1, 1)[0] = rec_obj(a); }
- (void)endCommandBuffer { rec_putn(RO_CB_END, 0, 0); }
- (id)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)d { rec_putn(RO_RE_BEGIN, 1, 1)[0] = rec_obj([d copy]); return g_rec_enc_singleton; }   // copied: the replay may reuse or change the descriptor afterwards
- (id)computeCommandEncoder { rec_putn(RO_CE_BEGIN, 0, 0); return g_rec_enc_singleton; }
@end

static DmRecCB *g_rec_cb_singleton;
static inline void rec_singletons_init(void) {
    if (__builtin_expect(!g_rec_enc_singleton, 0)) {
        g_rec_enc_singleton = [DmRecEnc new];
        g_rec_cb_singleton = [DmRecCB new];
    }
}

// The replay's entry points
static id rec_cb_new(void) { if (!rec_on()) return [g_dev newCommandBuffer]; rec_singletons_init(); rec_putn(RO_CB_NEW, 0, 0); return g_rec_cb_singleton; }
static id rec_table(id t) { if (!rec_on() || !t) return t; DmRecTable *s = [DmRecTable new]; s->real = t; return s; }
// The replay's main command buffer: committed once the uniform shadows queued so far are made (ubc_wait)
static void rec_commit(id cb, MTL4CommitOptions *o) {
    if (g_rec_cb_singleton && cb == (id)g_rec_cb_singleton) { uint64_t *q = rec_putn(RO_COMMIT, 1, 2); q[0] = rec_obj(o); q[1] = ubc_head(); return; }
    ubc_wait(ubc_head());
    id<MTL4CommandBuffer> buffers[] = {cb};
    if (o) [g_q4 commit:buffers count:1 options:o]; else [g_q4 commit:buffers count:1];
}
// An upload batch: its place in the queue is after what is recorded so far (it reads no uniform shadow)
static void rec_commit_upload(id cb, MTL4CommitOptions *o) {
    if (rec_on() && g_rb_started) { uint64_t *q = rec_putn(RO_COMMIT_REAL, 2, 2); q[0] = rec_obj(o); q[1] = rec_obj(cb); return; }
    id<MTL4CommandBuffer> buffers[] = {cb};
    if (o) [g_q4 commit:buffers count:1 options:o]; else [g_q4 commit:buffers count:1];
}
static void rec_signal(id ev, uint64_t v) { if (rec_on() && g_rb_started) { uint64_t *q = rec_putn(RO_SIGNAL, 1, 2); q[0] = rec_obj(ev); q[1] = v; } else [g_q4 signalEvent:ev value:v]; }
