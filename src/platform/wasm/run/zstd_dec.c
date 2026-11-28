/* zstd for the runners: one translation unit of the pinned upstream sources (facebook/zstd v1.5.7, BSD licence:
 * build/third_party/src/zstd/LICENSE), fetched by `tools/disc_pack.py fetch-zstd` and compiled by the build tools with
 * disc_pack.zstd_flags(). The decompressor reads the disc packs (run/disc.c; wpkg1); the compressor packs a co-op
 * join's state (run/app/netplay.cpp; wjoin3: hulk_zstd_pack / hulk_zstd_unpack below). Single-threaded, no legacy
 * formats, no assembly (arm64 and x86-64 alike). */
#undef ZSTD_MULTITHREAD                 /* (zstd_flags() defines it 0, and the compressor tests #ifdef) */
#define ZSTD_DEPS_NEED_MALLOC
#define XXH_NAMESPACE ZSTD_
#define XXH_PRIVATE_API
#define XXH_INLINE_ALL
#include "common/zstd_deps.h"

#include "common/debug.c"
#include "common/entropy_common.c"
#include "common/error_private.c"
#include "common/fse_decompress.c"
#include "common/zstd_common.c"

#include "decompress/huf_decompress.c"
#include "decompress/zstd_ddict.c"
#include "decompress/zstd_decompress.c"
#include "decompress/zstd_decompress_block.c"

#include "compress/fse_compress.c"
#include "compress/hist.c"
#include "compress/huf_compress.c"
#include "compress/zstd_compress_literals.c"
#include "compress/zstd_compress_sequences.c"
#include "compress/zstd_compress_superblock.c"
#include "compress/zstd_compress.c"
#include "compress/zstd_double_fast.c"
#include "compress/zstd_fast.c"
#include "compress/zstd_lazy.c"
#include "compress/zstd_ldm.c"
#include "compress/zstd_opt.c"
#include "compress/zstd_preSplit.c"

/* N bytes at SRC as one zstd frame at LEVEL (WINDOW_LOG > 0: long-distance matching with that window) into DST
 * (capacity CAP, at least hulk_zstd_bound(N)): the frame's size, or 0 */
size_t hulk_zstd_bound(size_t n) { return ZSTD_compressBound(n); }
size_t hulk_zstd_pack(const void* src, size_t n, void* dst, size_t cap, int level, int window_log) {
    ZSTD_CCtx* c = ZSTD_createCCtx();
    if (!c) return 0;
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, level);
    if (window_log > 0) {
        ZSTD_CCtx_setParameter(c, ZSTD_c_enableLongDistanceMatching, 1);
        ZSTD_CCtx_setParameter(c, ZSTD_c_windowLog, window_log);
    }
    size_t r = ZSTD_compress2(c, dst, cap, src, n);
    ZSTD_freeCCtx(c);
    return ZSTD_isError(r) ? 0 : r;
}
/* one frame of N bytes at SRC into exactly CAP bytes at DST: 1 when it held exactly that */
int hulk_zstd_unpack(const void* src, size_t n, void* dst, size_t cap) {
    ZSTD_DCtx* d = ZSTD_createDCtx();
    if (!d) return 0;
    ZSTD_DCtx_setParameter(d, ZSTD_d_windowLogMax, 27);
    size_t r = ZSTD_decompressDCtx(d, dst, cap, src, n);
    ZSTD_freeDCtx(d);
    return !ZSTD_isError(r) && r == cap;
}
