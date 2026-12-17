/*
 * Ext4Recover - ext4 삭제 파일 복구 도구
 *
 * Copyright (c) 2026 Jylees. All rights reserved.
 *
 * 소스는 공개하지만 오픈 소스가 아닙니다. 저작권자의 서면 허락 없이
 * 복제, 수정, 재배포, 상업적 이용을 할 수 없습니다. LICENSE 참고.
 *
 * 동작 방식
 *   ext4 는 파일을 지울 때 아이노드의 크기를 0 으로 만들고 익스텐트(데이터 위치)를
 *   비워 버린다. 그래서 NTFS 처럼 지운 기록만 보고는 내용을 찾을 수 없다.
 *   대신 저널(변경 기록)에는 지우기 전의 아이노드 테이블 블록 사본이 남아 있는
 *   경우가 많다. 그 사본에서 익스텐트를 되살리고, 디렉터리 블록에서 지워진
 *   이름을 주워 경로를 붙인다. 위치 정보가 아예 없으면 빈 블록을 뒤져
 *   파일 머리(JPEG/PNG/PDF/ZIP)를 찾는 카빙으로 건진다.
 *
 * 원본은 읽기만 한다 (O_RDONLY). 복구한 파일은 다른 파일 시스템에 저장한다.
 *
 * 빌드: gcc -O2 -static -o ext4recover ext4recover.c
 */
#define _FILE_OFFSET_BITS 64
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/statvfs.h>

#define VERSION "1.0.0"

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;

/* ---- 색 (Nord 팔레트, NtfsRecover 와 같은 톤) ---------------------------- */

static int g_color;
#define C_FROST  "38;2;136;192;208"
#define C_BLUE   "38;2;129;161;193"
#define C_GREEN  "38;2;163;190;140"
#define C_YELLOW "38;2;235;203;139"
#define C_RED    "38;2;191;97;106"
#define C_DIM    "38;2;110;120;140"
#define C_BRIGHT "38;2;236;239;244"
#define C_ORANGE "38;2;208;135;112"
#define C_PURPLE "38;2;180;142;173"

static void cput(const char *code, const char *s)
{
    if (g_color) printf("\x1b[%sm%s\x1b[0m", code, s); else fputs(s, stdout);
}

static void cprintf(const char *code, const char *fmt, ...)
{
    char buf[1024];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    cput(code, buf);
}

static void fail(const char *fmt, ...)
{
    char buf[1024];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    int c = isatty(2) && !getenv("NO_COLOR");
    if (c) fprintf(stderr, "\x1b[%sm[-] Error:\x1b[0m %s\n", C_RED, buf);
    else fprintf(stderr, "[-] Error: %s\n", buf);
    exit(1);
}

static void *xmalloc(size_t n) { void *p = calloc(1, n ? n : 1); if (!p) fail("Out of memory"); return p; }
static void *xrealloc(void *p, size_t n) { p = realloc(p, n); if (!p) fail("Out of memory"); return p; }

/* 콘솔에서 한글은 두 칸을 차지한다. 표 칸을 맞추려고 화면 폭을 따로 센다. */
static int disp_width(const char *s)
{
    int w = 0;
    const u8 *p = (const u8 *)s;
    while (*p) {
        if (*p < 0x80) { w++; p++; }
        else if ((*p & 0xE0) == 0xC0) { w++; p += 2; }
        else if ((*p & 0xF0) == 0xE0) { w += (*p >= 0xEA && *p <= 0xED) || *p == 0xE3 ? 2 : 1; p += 3; }
        else { w += 2; p += 4; }
    }
    return w;
}

static void cpad(const char *code, const char *s, int width)
{
    if (code) cput(code, s); else fputs(s, stdout);
    for (int i = disp_width(s); i < width; i++) putchar(' ');
}

/* ---- 원본 읽기 ------------------------------------------------------------ */

static int g_fd = -1;
static int g_direct;            /* 장치는 O_DIRECT 로 연다 */

/* 마운트된 장치를 페이지 캐시를 거쳐 읽으면, jbd2 가 캐시를 건너뛰고 쓴 저널 블록이
 * 옛 내용(대개 0)으로 보인다. 그래서 장치는 캐시 없이 직접 읽는다.
 * O_DIRECT 는 위치·크기·버퍼가 정렬돼야 해서 4K 단위로 받아 필요한 부분만 복사한다. */
static void read_direct(u64 off, u8 *out, size_t len)
{
    static u8 *bounce; const size_t CH = 1 << 20;
    if (!bounce && posix_memalign((void **)&bounce, 4096, CH)) { fprintf(stderr, "Out of memory\n"); exit(1); }
    while (len) {
        u64 start = off & ~(u64)4095;
        size_t skip = (size_t)(off - start);
        size_t want = skip + len; if (want > CH) want = CH;
        size_t aligned = (want + 4095) & ~(size_t)4095;
        ssize_t r;
        do r = pread(g_fd, bounce, aligned, (off_t)start); while (r < 0 && errno == EINTR);
        if (r < 0) { fprintf(stderr, "[-] Error: Read failed (offset %llu): %s\n", (unsigned long long)off, strerror(errno)); exit(1); }
        if ((size_t)r <= skip) { memset(out, 0, len); return; }
        size_t got = (size_t)r - skip; if (got > len) got = len;
        memcpy(out, bounce + skip, got);
        out += got; off += got; len -= got;
    }
}

static void read_at(u64 off, void *buf, size_t len)
{
    if (g_direct) { read_direct(off, buf, len); return; }
    u8 *p = buf;
    while (len) {
        ssize_t r = pread(g_fd, p, len, (off_t)off);
        if (r < 0) { if (errno == EINTR) continue; fail("Read failed (offset %llu): %s", (unsigned long long)off, strerror(errno)); }
        if (r == 0) { memset(p, 0, len); return; }   /* 이미지 끝을 넘으면 0 으로 */
        p += r; len -= (size_t)r; off += (u64)r;
    }
}

static u16 le16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u32 be32(const u8 *p) { return (u32)p[3] | (u32)p[2] << 8 | (u32)p[1] << 16 | (u32)p[0] << 24; }
static u16 be16(const u8 *p) { return (u16)(p[1] | p[0] << 8); }

/* ---- 파일 시스템 정보 ----------------------------------------------------- */

typedef struct { u64 block_bitmap, inode_table; u16 flags; } Group;

static u32 bs;                 /* 블록 크기 */
static u64 blocks_count;
static u32 inodes_count, ipg, bpg, isize, first_data_block, journal_inum;
static u32 ngroups, itb_per_group;
static Group *groups;
static int feat_64bit;

#define BG_BLOCK_UNINIT 0x2
#define EXT4_EXTENTS_FL 0x80000
#define EXT4_INLINE_FL  0x10000000
#define EXT_MAGIC 0xF30A

static void read_block(u64 blk, u8 *buf) { read_at(blk * bs, buf, bs); }

static void open_fs(void)
{
    u8 sb[1024];
    read_at(1024, sb, sizeof sb);
    if (le16(sb + 0x38) != 0xEF53)
        fail("Not an ext2/3/4 file system (no superblock magic)");
    inodes_count = le32(sb + 0x0);
    first_data_block = le32(sb + 0x14);
    bs = 1024u << le32(sb + 0x18);
    bpg = le32(sb + 0x20);
    ipg = le32(sb + 0x28);
    isize = le32(sb + 0x4C) == 0 ? 128 : le16(sb + 0x58);
    u32 incompat = le32(sb + 0x60);
    feat_64bit = (incompat & 0x80) != 0;
    blocks_count = le32(sb + 0x4);
    if (feat_64bit) blocks_count |= (u64)le32(sb + 0x150) << 32;
    journal_inum = (le32(sb + 0x5C) & 0x4) ? le32(sb + 0xE0) : 0;
    if (bs < 1024 || bs > 65536 || !ipg || !bpg || isize < 128 || isize > bs)
        fail("Superblock values look invalid (damaged or not ext4)");

    ngroups = (u32)((blocks_count - first_data_block + bpg - 1) / bpg);
    itb_per_group = (ipg * isize + bs - 1) / bs;
    u32 dsz = feat_64bit ? le16(sb + 0xFE) : 32;
    if (dsz < 32) dsz = 32;

    u64 gdt_off = (u64)(first_data_block + 1) * bs;
    u8 *gd = xmalloc((size_t)ngroups * dsz);
    read_at(gdt_off, gd, (size_t)ngroups * dsz);
    groups = xmalloc(sizeof(Group) * ngroups);
    for (u32 g = 0; g < ngroups; g++) {
        u8 *d = gd + (size_t)g * dsz;
        groups[g].block_bitmap = le32(d + 0x0);
        groups[g].inode_table = le32(d + 0x8);
        groups[g].flags = le16(d + 0x12);
        if (dsz >= 64) {
            groups[g].block_bitmap |= (u64)le32(d + 0x20) << 32;
            groups[g].inode_table |= (u64)le32(d + 0x28) << 32;
        }
    }
    free(gd);
}

static void read_inode(u32 ino, u8 *buf)
{
    u32 g = (ino - 1) / ipg, i = (ino - 1) % ipg;
    read_at(groups[g].inode_table * bs + (u64)i * isize, buf, isize);
}

static int journal_copy(u64 fsblk, u8 *buf);

/* 블록이 지금 다른 파일에 쓰이고 있는지. 그룹 비트맵 하나를 캐시해 둔다. */
static int block_in_use(u64 blk)
{
    static u8 *bm, *jbm; static long cached = -1;
    if (blk >= blocks_count || blk < first_data_block) return 1;
    u32 g = (u32)((blk - first_data_block) / bpg), idx = (u32)((blk - first_data_block) % bpg);
    if (groups[g].flags & BG_BLOCK_UNINIT) return 0;
    if (!bm) { bm = xmalloc(bs); jbm = xmalloc(bs); }
    if (cached != (long)g) {
        read_block(groups[g].block_bitmap, bm);
        /* 마운트된 채로 막 지웠으면 해제된 비트맵이 아직 저널에만 있다. 둘 중 하나라도 비었다고 하면 빈 블록 */
        if (journal_copy(groups[g].block_bitmap, jbm))
            for (u32 k = 0; k < bs; k++) bm[k] &= jbm[k];
        cached = g;
    }
    return (bm[idx >> 3] >> (idx & 7)) & 1;
}

/* 아이노드 테이블 블록 -> (그룹, 블록 순번). 그룹 시작 블록 순으로 정렬해 두고 이분 탐색 */
typedef struct { u64 start; u32 group; } ItRange;
static ItRange *itr;

static int cmp_itr(const void *a, const void *b)
{
    u64 x = ((const ItRange *)a)->start, y = ((const ItRange *)b)->start;
    return x < y ? -1 : x > y;
}

static void build_itable_index(void)
{
    itr = xmalloc(sizeof(ItRange) * ngroups);
    for (u32 g = 0; g < ngroups; g++) { itr[g].start = groups[g].inode_table; itr[g].group = g; }
    qsort(itr, ngroups, sizeof(ItRange), cmp_itr);
}

/* 이 블록이 아이노드 테이블이면 그 블록의 첫 아이노드 번호, 아니면 0 */
static u32 itable_first_ino(u64 blk)
{
    long lo = 0, hi = (long)ngroups - 1, hit = -1;
    while (lo <= hi) {
        long mid = (lo + hi) / 2;
        if (itr[mid].start <= blk) { hit = mid; lo = mid + 1; } else hi = mid - 1;
    }
    if (hit < 0) return 0;
    u64 off = blk - itr[hit].start;
    if (off >= itb_per_group) return 0;
    return itr[hit].group * ipg + (u32)(off * (bs / isize)) + 1;
}

/* ---- 저널 ---------------------------------------------------------------- */

typedef struct { u64 fsblk, jblk; u32 seq; u8 escaped; } JEntry;
static JEntry *jent; static size_t njent, capjent;

#define JBD2_MAGIC 0xC03B3998

/* 익스텐트 트리를 따라가며 (논리 블록, 물리 블록, 길이) 를 넘겨준다.
 * 지워진 파일은 인덱스 블록이 이미 비어 있을 수 있어서, 디스크가 이상하면
 * 저널 사본에서 같은 블록을 찾아 대신 읽는다. */
typedef void (*ExtentFn)(void *ctx, u64 lblk, u64 pblk, u32 len, int uninit);

static int journal_copy(u64 fsblk, u8 *buf);

static int valid_ext_header(const u8 *h, int depth_expected)
{
    if (le16(h) != EXT_MAGIC) return 0;
    if (le16(h + 2) == 0) return 0;
    if (depth_expected >= 0 && le16(h + 6) != depth_expected) return 0;
    return 1;
}

static void walk_extents(const u8 *node, int bytes, ExtentFn fn, void *ctx, int level)
{
    if (level > 6 || le16(node) != EXT_MAGIC) return;
    u16 n = le16(node + 2), depth = le16(node + 6);
    if (12 + n * 12 > bytes) n = (u16)((bytes - 12) / 12);
    for (u16 i = 0; i < n; i++) {
        const u8 *e = node + 12 + i * 12;
        if (depth == 0) {
            u32 l = le32(e);
            u16 len = le16(e + 4);
            int uninit = len > 32768;
            if (uninit) len -= 32768;
            u64 p = (u64)le16(e + 6) << 32 | le32(e + 8);
            if (len && p + len <= blocks_count) fn(ctx, l, p, len, uninit);
        } else {
            u64 child = (u64)le16(e + 8) << 32 | le32(e + 4);
            if (child >= blocks_count) continue;
            u8 *b = xmalloc(bs);
            read_block(child, b);
            if (!valid_ext_header(b, depth - 1) && !(journal_copy(child, b) && valid_ext_header(b, depth - 1))) {
                free(b); continue;
            }
            walk_extents(b, (int)bs, fn, ctx, level + 1);
            free(b);
        }
    }
}

/* 옛 ext2/3 방식(간접 블록) 파일 */
static void walk_indirect_level(u64 blk, int level, u64 *lblk, ExtentFn fn, void *ctx)
{
    u32 per = bs / 4;
    if (blk == 0 || blk >= blocks_count) { u64 skip = 1; for (int i = 0; i < level; i++) skip *= per; *lblk += skip; return; }
    u8 *b = xmalloc(bs);
    read_block(blk, b);
    int empty = 1;
    for (u32 i = 0; i < per && empty; i++) if (le32(b + i * 4)) empty = 0;
    if (empty) journal_copy(blk, b);
    for (u32 i = 0; i < per; i++) {
        u32 p = le32(b + i * 4);
        if (level == 1) { if (p && p < blocks_count) fn(ctx, *lblk, p, 1, 0); (*lblk)++; }
        else walk_indirect_level(p, level - 1, lblk, fn, ctx);
    }
    free(b);
}

static void walk_blocks(const u8 *inode, ExtentFn fn, void *ctx)
{
    u32 flags = le32(inode + 0x20);
    const u8 *iblock = inode + 0x28;
    if (flags & EXT4_INLINE_FL) return;
    if (flags & EXT4_EXTENTS_FL) { walk_extents(iblock, 60, fn, ctx, 0); return; }
    u64 l = 0;
    for (int i = 0; i < 12; i++, l++) { u32 p = le32(iblock + i * 4); if (p && p < blocks_count) fn(ctx, l, p, 1, 0); }
    walk_indirect_level(le32(iblock + 48), 1, &l, fn, ctx);
    walk_indirect_level(le32(iblock + 52), 2, &l, fn, ctx);
    walk_indirect_level(le32(iblock + 56), 3, &l, fn, ctx);
}

typedef struct { u64 *map; u64 n; } JMap;
static void jmap_fn(void *ctx, u64 l, u64 p, u32 len, int uninit)
{
    (void)uninit;
    JMap *m = ctx;
    for (u32 i = 0; i < len; i++) if (l + i < m->n) m->map[l + i] = p + i;
}

static void add_jentry(u64 fsblk, u64 jblk, u32 seq, int esc)
{
    if (njent == capjent) { capjent = capjent ? capjent * 2 : 1024; jent = xrealloc(jent, capjent * sizeof(JEntry)); }
    jent[njent].fsblk = fsblk; jent[njent].jblk = jblk; jent[njent].seq = seq; jent[njent].escaped = (u8)esc;
    njent++;
}

/* 저널 영역을 처음부터 끝까지 훑는다. 커밋이 끝난 최근 기록뿐 아니라 한 바퀴 돌기 전
 * 옛 기록까지 남아 있으므로, 순서대로 재생하지 않고 설명 블록을 모두 줍는다. */
static void scan_journal(void)
{
    if (!journal_inum) return;
    u8 *ino = xmalloc(isize);
    read_inode(journal_inum, ino);
    u64 jsize = le32(ino + 0x4) | (u64)le32(ino + 0x6C) << 32;
    JMap m; m.n = jsize / bs; if (!m.n) { free(ino); return; }
    m.map = xmalloc(m.n * sizeof(u64));
    walk_blocks(ino, jmap_fn, &m);
    free(ino);

    u8 *b = xmalloc(bs);
    if (!m.map[0]) { free(b); free(m.map); return; }
    read_block(m.map[0], b);
    if (be32(b) != JBD2_MAGIC) { free(b); free(m.map); return; }
    u32 btype = be32(b + 4);
    u32 maxlen = be32(b + 0x10), first = be32(b + 0x14);
    u32 incompat = btype == 4 ? be32(b + 0x28) : 0;
    int j64 = (incompat & 0x2) != 0, csum2 = (incompat & 0x8) != 0, csum3 = (incompat & 0x10) != 0;
    int tagsz = csum3 ? (j64 ? 16 : 12) : 8 + (j64 ? 4 : 0) + (csum2 ? 2 : 0);
    int tail = (csum2 || csum3) ? 4 : 0;
    if (maxlen > m.n) maxlen = (u32)m.n;
    if (first == 0 || first >= maxlen) first = 1;
    u32 ring = maxlen - first;

    /* 저널은 대개 디스크에 연속으로 놓여 있으므로 1MB 씩 묶어서 읽는다 */
    const u32 RUN = (1u << 20) / bs ? (1u << 20) / bs : 1;
    u8 *chunk = xmalloc((size_t)RUN * bs);
    u32 cstart = 0, clen = 0;
    for (u32 i = first; i < maxlen; i++) {
        if (!m.map[i]) continue;
        if (i < cstart || i >= cstart + clen) {
            cstart = i; clen = 1;
            while (clen < RUN && i + clen < maxlen && m.map[i + clen] == m.map[i] + clen) clen++;
            read_at(m.map[i] * bs, chunk, (size_t)clen * bs);
        }
        const u8 *cb = chunk + (size_t)(i - cstart) * bs;
        if (be32(cb) != JBD2_MAGIC || be32(cb + 4) != 1) continue;   /* 1 = 설명 블록 */
        memcpy(b, cb, bs);
        u32 seq = be32(b + 8);
        u32 off = 12, k = 0;
        while (off + (u32)tagsz <= bs - (u32)tail) {
            const u8 *t = b + off;
            u64 fsblk = be32(t);
            u32 flags = csum3 ? be32(t + 4) : be16(t + 6);
            if (j64) fsblk |= (u64)be32(t + 8) << 32;
            u32 jl = first + (i - first + 1 + k) % ring;
            if (fsblk < blocks_count && m.map[jl]) add_jentry(fsblk, m.map[jl], seq, flags & 1);
            off += (u32)tagsz;
            if (!(flags & 2)) off += 16;   /* SAME_UUID 가 없으면 UUID 16바이트가 붙는다 */
            k++;
            if (flags & 8) break;          /* LAST_TAG */
        }
    }
    free(chunk); free(b); free(m.map);
}

/* 블록별 가장 최근 저널 사본을 빨리 찾으려고 (블록, 순번) 순으로 정렬해 둔 색인 */
static size_t *jlatest; static size_t njlatest;

static int cmp_jent_idx(const void *a, const void *b)
{
    const JEntry *x = &jent[*(const size_t *)a], *y = &jent[*(const size_t *)b];
    if (x->fsblk != y->fsblk) return x->fsblk < y->fsblk ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static size_t *jsorted;        /* 모든 사본, (블록, 순번) 순 */

static void build_journal_index(void)
{
    jsorted = xmalloc(sizeof(size_t) * (njent + 1));
    for (size_t i = 0; i < njent; i++) jsorted[i] = i;
    qsort(jsorted, njent, sizeof(size_t), cmp_jent_idx);
    jlatest = xmalloc(sizeof(size_t) * (njent + 1));
    for (size_t i = 0; i < njent; i++)
        if (i + 1 == njent || jent[jsorted[i + 1]].fsblk != jent[jsorted[i]].fsblk) jlatest[njlatest++] = jsorted[i];
}

/* 이 블록의 가장 최근 저널 사본 위치, 없으면 NULL */
static const JEntry *journal_latest(u64 fsblk)
{
    long lo = 0, hi = (long)njlatest - 1;
    while (lo <= hi) {
        long mid = (lo + hi) / 2;
        u64 b = jent[jlatest[mid]].fsblk;
        if (b == fsblk) return &jent[jlatest[mid]];
        if (b < fsblk) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

static void read_journal_block(const JEntry *e, u8 *buf);

/* 이 블록의 가장 최근 저널 사본 (escape 된 첫 4바이트 복원 포함) */
static int journal_copy(u64 fsblk, u8 *buf)
{
    const JEntry *e = journal_latest(fsblk);
    if (!e) return 0;
    read_journal_block(e, buf);
    return 1;
}

static void read_journal_block(const JEntry *e, u8 *buf)
{
    read_block(e->jblk, buf);
    if (e->escaped) { buf[0] = 0xC0; buf[1] = 0x3B; buf[2] = 0x39; buf[3] = 0x98; }
}

/* ---- 후보 (지워진 아이노드) ------------------------------------------------ */

typedef struct {
    u32 ino;
    u8 *inode;           /* 저널에서 되살린 아이노드 (없으면 NULL) */
    u32 seq;
    u32 dtime;
    int is_dir;
    char *name; u32 parent; int name_deleted;
    u64 nblocks, used_blocks;
    char path[4096];
    int path_known;
} Cand;

static Cand *cands; static size_t ncands, capcands;
static long *cand_hash; static size_t hash_cap;

static size_t hslot(u32 ino) { return ((size_t)ino * 2654435761u) & (hash_cap - 1); }

static long find_cand(u32 ino)
{
    if (!hash_cap) return -1;
    for (size_t s = hslot(ino);; s = (s + 1) & (hash_cap - 1)) {
        if (cand_hash[s] < 0) return -1;
        if (cands[cand_hash[s]].ino == ino) return cand_hash[s];
    }
}

static void rehash(void)
{
    size_t nc = hash_cap ? hash_cap * 2 : 1024;
    free(cand_hash);
    cand_hash = xmalloc(nc * sizeof(long));
    for (size_t i = 0; i < nc; i++) cand_hash[i] = -1;
    hash_cap = nc;
    for (size_t i = 0; i < ncands; i++) {
        size_t s = hslot(cands[i].ino);
        while (cand_hash[s] >= 0) s = (s + 1) & (hash_cap - 1);
        cand_hash[s] = (long)i;
    }
}

static Cand *get_cand(u32 ino, int create)
{
    long i = find_cand(ino);
    if (i >= 0) return &cands[i];
    if (!create) return NULL;
    if (ncands == capcands) { capcands = capcands ? capcands * 2 : 256; cands = xrealloc(cands, capcands * sizeof(Cand)); }
    if ((ncands + 1) * 2 > hash_cap) { ncands++; rehash(); ncands--; }
    Cand *c = &cands[ncands];
    memset(c, 0, sizeof *c);
    c->ino = ino;
    size_t s = hslot(ino);
    while (cand_hash[s] >= 0) s = (s + 1) & (hash_cap - 1);
    cand_hash[s] = (long)ncands;
    ncands++;
    return c;
}

static int inode_is_deleted(const u8 *in) { return le16(in + 0x1A) == 0 && (le32(in + 0x14) != 0 || le16(in) == 0); }


/* 지우기 전 아이노드로 쓸 만한가: 링크가 있고, 파일이나 폴더이고, 데이터 위치가 남아 있음 */
static int usable_old_inode(const u8 *in)
{
    u16 mode = le16(in);
    u16 type = mode & 0xF000;
    if (type != 0x8000 && type != 0x4000) return 0;
    if (le16(in + 0x1A) == 0) return 0;
    u32 flags = le32(in + 0x20);
    if (flags & EXT4_INLINE_FL) return 1;
    if (flags & EXT4_EXTENTS_FL) return le16(in + 0x28) == EXT_MAGIC && le16(in + 0x2A) > 0;
    for (int i = 0; i < 15; i++) if (le32(in + 0x28 + i * 4)) return 1;
    return 0;
}

/* 저널에 사본이 있는 아이노드 테이블 블록마다:
 *  1) 지금 상태를 본다. 마운트된 채로 막 지웠으면 디스크의 아이노드 테이블은 아직
 *     옛 모습이고 삭제는 저널의 최신 사본에만 있으므로 둘 다 확인한다.
 *  2) 지금 지워진 아이노드라면, 삭제가 기록되기 전의 사본 중 가장 최근 것을 쓴다. */
static void collect_from_journal(void)
{
    u32 per = bs / isize;
    u8 *disk = xmalloc(bs), *latest = xmalloc(bs), *b = xmalloc(bs);
    u8 *del = xmalloc(per); u32 *del_seq = xmalloc(per * sizeof(u32)), *dtime = xmalloc(per * sizeof(u32));
    for (size_t a = 0; a < njent;) {
        size_t z = a;
        u64 fsblk = jent[jsorted[a]].fsblk;
        while (z < njent && jent[jsorted[z]].fsblk == fsblk) z++;
        u32 first = itable_first_ino(fsblk);
        if (!first) { a = z; continue; }

        read_block(fsblk, disk);
        const JEntry *le = &jent[jsorted[z - 1]];
        read_journal_block(le, latest);
        int any = 0;
        for (u32 s = 0; s < per; s++) {
            const u8 *di = disk + s * isize, *ji = latest + s * isize;
            int d = inode_is_deleted(di), j = inode_is_deleted(ji);
            del[s] = (u8)(d || j);
            del_seq[s] = j ? le->seq : 0xFFFFFFFFu;
            dtime[s] = le32(di + 0x14) ? le32(di + 0x14) : le32(ji + 0x14);
            any |= del[s];
        }
        if (!any) { a = z; continue; }

        for (size_t k = a; k < z; k++) {
            const JEntry *e = &jent[jsorted[k]];
            read_journal_block(e, b);
            for (u32 s = 0; s < per; s++) {
                u32 ino = first + s;
                if (!del[s] || ino < 11 || ino > inodes_count) continue;
                const u8 *in = b + s * isize;
                if (!usable_old_inode(in)) continue;
                if (e->seq >= del_seq[s]) continue;      /* 삭제 이후 기록이면 쓸모없음 */
                Cand *c = get_cand(ino, 1);
                if (c->inode && c->seq >= e->seq) continue;
                if (!c->inode) c->inode = xmalloc(isize);
                memcpy(c->inode, in, isize);
                c->seq = e->seq;
                c->dtime = dtime[s];
                c->is_dir = (le16(in) & 0xF000) == 0x4000;
            }
        }
        a = z;
    }
    free(disk); free(latest); free(b); free(del); free(del_seq); free(dtime);
}

/* --all: 저널 사본이 없는 지워진 아이노드도 목록에 넣는다 (위치 정보 없음) */
static void collect_all_deleted(void)
{
    u8 *buf = xmalloc((size_t)itb_per_group * bs);
    for (u32 g = 0; g < ngroups; g++) {
        read_at(groups[g].inode_table * bs, buf, (size_t)itb_per_group * bs);
        for (u32 i = 0; i < ipg; i++) {
            u32 ino = g * ipg + i + 1;
            if (ino < 11) continue;
            const u8 *in = buf + (size_t)i * isize;
            u16 type = le16(in) & 0xF000;
            u32 dt = le32(in + 0x14);
            if ((type == 0x8000 || type == 0x4000) && le16(in + 0x1A) == 0 && dt) {
                Cand *c = get_cand(ino, 1);
                if (!c->inode) { c->dtime = dt; c->is_dir = type == 0x4000; }
            }
        }
    }
    free(buf);
}

/* ---- 이름 찾기 ------------------------------------------------------------- */

typedef struct { u32 ino, parent, seq; char *name; int hidden, score; u8 ftype; } NameRec;
static NameRec *names; static size_t nnames, capnames;

/* 살아 있는 폴더의 경로 (폴더 아이노드 -> 경로) */
typedef struct { u32 ino; char *path; } DirPath;
static DirPath *dirpaths; static size_t ndirpaths, capdirpaths;

/* 블록 -> 그 블록을 쓰던 폴더 아이노드 */
typedef struct { u64 blk; u32 dir; } BlkOwner;
static BlkOwner *owners; static size_t nowners, capowners;

static void add_name(u32 ino, u32 parent, const char *nm, int len, int hidden, int score, u32 seq, u8 ftype)
{
    if (nnames == capnames) { capnames = capnames ? capnames * 2 : 1024; names = xrealloc(names, capnames * sizeof(NameRec)); }
    names[nnames].ftype = ftype;
    names[nnames].ino = ino; names[nnames].parent = parent; names[nnames].hidden = hidden; names[nnames].score = score; names[nnames].seq = seq;
    names[nnames].name = xmalloc((size_t)len + 1);
    memcpy(names[nnames].name, nm, (size_t)len);
    nnames++;
}

static int plausible_name(const u8 *s, int len)
{
    if (len <= 0) return 0;
    if (len == 1 && s[0] == '.') return 0;
    if (len == 2 && s[0] == '.' && s[1] == '.') return 0;
    for (int i = 0; i < len; i++) if (s[i] == 0 || s[i] == '/' || s[i] < 0x20) return 0;
    return 1;
}

/* 디렉터리 블록 하나를 읽는다. 살아 있는 항목 사이의 남는 공간(rec_len 꼬리)에
 * 지워진 항목이 그대로 남아 있으므로 거기도 4바이트 단위로 훑는다. */
static int parse_dir_block(const u8 *b, u32 dir, int from_journal, u32 seq)
{
    /* 먼저 rec_len 사슬이 블록 끝까지 정확히 이어지는지 본다 - 아니면 디렉터리 블록이 아님 */
    u32 off = 0;
    while (off < bs) {
        u16 rl = le16(b + off + 4);
        if (rl < 12 || (rl & 3) || off + rl > bs) return 0;
        off += rl;
    }
    off = 0;
    while (off < bs) {
        u32 ino = le32(b + off);
        u16 rl = le16(b + off + 4);
        u8 nl = b[off + 6];
        if (ino && ino <= inodes_count && plausible_name(b + off + 8, nl) && 8u + nl <= rl)
            add_name(ino, dir, (const char *)b + off + 8, nl, 0, from_journal ? 3 : 2, seq, b[off + 7]);
        else if (!ino && nl && plausible_name(b + off + 8, nl) && 8u + nl <= rl) { /* 블록 첫 항목이 지워지면 inode 만 0 */ }
        u32 used = ino ? ((8u + nl + 3) & ~3u) : 0;
        for (u32 p = off + (used ? used : 12); p + 12 <= off + rl; p += 4) {
            u32 hino = le32(b + p);
            u16 hrl = le16(b + p + 4);
            u8 hnl = b[p + 6], ht = b[p + 7];
            if (!hino || hino > inodes_count || hino < 11 || !hnl || ht > 7) continue;
            if (hrl < 12 || (hrl & 3) || 8u + hnl > hrl || p + 8 + hnl > bs) continue;
            if (!plausible_name(b + p + 8, hnl)) continue;
            add_name(hino, dir, (const char *)b + p + 8, hnl, 1, 1, seq, ht);
            p += ((8u + hnl + 3) & ~3u) - 4;
        }
        off += rl;
    }
    return 1;
}

static void add_owner(u64 blk, u32 dir)
{
    if (nowners == capowners) { capowners = capowners ? capowners * 2 : 1024; owners = xrealloc(owners, capowners * sizeof(BlkOwner)); }
    owners[nowners].blk = blk; owners[nowners].dir = dir; nowners++;
}

static int cmp_owner(const void *a, const void *b)
{
    u64 x = ((const BlkOwner *)a)->blk, y = ((const BlkOwner *)b)->blk;
    return x < y ? -1 : x > y;
}

static u32 owner_of(u64 blk)
{
    long lo = 0, hi = (long)nowners - 1;
    while (lo <= hi) {
        long mid = (lo + hi) / 2;
        if (owners[mid].blk == blk) return owners[mid].dir;
        if (owners[mid].blk < blk) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

typedef struct { u32 dir; u64 *blks; size_t n, cap; } DirBlocks;
static void dirblk_fn(void *ctx, u64 l, u64 p, u32 len, int uninit)
{
    (void)l; (void)uninit;
    DirBlocks *d = ctx;
    for (u32 i = 0; i < len; i++) {
        if (d->n == d->cap) { d->cap = d->cap ? d->cap * 2 : 16; d->blks = xrealloc(d->blks, d->cap * sizeof(u64)); }
        d->blks[d->n++] = p + i;
    }
}

/* 폴더가 수십만 개여도 빨리 찾도록 아이노드 번호로 해시 */
static long *dp_hash; static size_t dp_cap;

static void dp_insert(size_t idx)
{
    size_t s = ((size_t)dirpaths[idx].ino * 2654435761u) & (dp_cap - 1);
    while (dp_hash[s] >= 0) s = (s + 1) & (dp_cap - 1);
    dp_hash[s] = (long)idx;
}

static void add_dirpath(u32 ino, const char *path)
{
    if (ndirpaths == capdirpaths) { capdirpaths = capdirpaths ? capdirpaths * 2 : 256; dirpaths = xrealloc(dirpaths, capdirpaths * sizeof(DirPath)); }
    dirpaths[ndirpaths].ino = ino; dirpaths[ndirpaths].path = strdup(path); ndirpaths++;
    if (ndirpaths * 2 > dp_cap) {
        free(dp_hash);
        dp_cap = dp_cap ? dp_cap * 2 : 1024;
        dp_hash = xmalloc(dp_cap * sizeof(long));
        for (size_t i = 0; i < dp_cap; i++) dp_hash[i] = -1;
        for (size_t i = 0; i < ndirpaths; i++) dp_insert(i);
    } else dp_insert(ndirpaths - 1);
}

static const char *live_dir_path(u32 ino)
{
    if (!dp_cap) return NULL;
    for (size_t s = ((size_t)ino * 2654435761u) & (dp_cap - 1);; s = (s + 1) & (dp_cap - 1)) {
        if (dp_hash[s] < 0) return NULL;
        if (dirpaths[dp_hash[s]].ino == ino) return dirpaths[dp_hash[s]].path;
    }
}

/* 루트에서 시작해 살아 있는 폴더를 모두 돈다. 경로를 만들고 지워진 이름도 줍는다. */
static void walk_live_tree(void)
{
    u32 *queue = xmalloc(sizeof(u32) * 1024); size_t qh = 0, qt = 0, qcap = 1024;
    queue[qt++] = 2;
    add_dirpath(2, "");
    u8 *in = xmalloc(isize), *b = xmalloc(bs);
    size_t visited = 0;
    while (qh < qt) {
        u32 dir = queue[qh++];
        if (++visited > inodes_count) break;
        read_inode(dir, in);
        if ((le16(in) & 0xF000) != 0x4000 || le16(in + 0x1A) == 0) continue;
        DirBlocks d = { dir, NULL, 0, 0 };
        walk_blocks(in, dirblk_fn, &d);
        const char *mypath = live_dir_path(dir);
        char *base = strdup(mypath ? mypath : "");
        for (size_t k = 0; k < d.n; k++) {
            add_owner(d.blks[k], dir);
            read_block(d.blks[k], b);
            size_t before = nnames;
            if (!parse_dir_block(b, dir, 0, 0)) continue;
            for (size_t n = before; n < nnames; n++) {
                if (names[n].hidden) continue;
                if (names[n].ftype != 2 || live_dir_path(names[n].ino)) continue;   /* 2 = 폴더 */
                char p[4096];
                snprintf(p, sizeof p, "%s/%s", base, names[n].name);
                add_dirpath(names[n].ino, p);
                if (qt == qcap) { qcap *= 2; queue = xrealloc(queue, qcap * sizeof(u32)); }
                queue[qt++] = names[n].ino;
            }
        }
        free(base); free(d.blks);
    }
    free(queue); free(in); free(b);
}

static void collect_names(void)
{
    walk_live_tree();
    /* 지워진 폴더의 블록 주인도 등록 (저널에서 되살린 폴더 아이노드 기준) */
    for (size_t i = 0; i < ncands; i++) {
        if (!cands[i].inode || !cands[i].is_dir) continue;
        DirBlocks d = { cands[i].ino, NULL, 0, 0 };
        walk_blocks(cands[i].inode, dirblk_fn, &d);
        for (size_t k = 0; k < d.n; k++) add_owner(d.blks[k], cands[i].ino);
        free(d.blks);
    }
    qsort(owners, nowners, sizeof(BlkOwner), cmp_owner);

    /* 지워진 폴더의 블록 (아직 덮어쓰이지 않았으면 디스크에서) */
    u8 *b = xmalloc(bs);
    for (size_t i = 0; i < ncands; i++) {
        if (!cands[i].inode || !cands[i].is_dir) continue;
        DirBlocks d = { cands[i].ino, NULL, 0, 0 };
        walk_blocks(cands[i].inode, dirblk_fn, &d);
        for (size_t k = 0; k < d.n; k++) { read_block(d.blks[k], b); parse_dir_block(b, cands[i].ino, 0, 0); }
        free(d.blks);
    }
    /* 저널에 남은 디렉터리 블록 사본 - 지우기 직전 모습이라 이름이 온전하다 */
    for (size_t i = 0; i < njent; i++) {
        u32 dir = owner_of(jent[i].fsblk);
        if (!dir) continue;
        read_journal_block(&jent[i], b);
        parse_dir_block(b, dir, 1, jent[i].seq);
    }
    free(b);
}

static int cmp_name_ino(const void *a, const void *b)
{
    u32 x = ((const NameRec *)a)->ino, y = ((const NameRec *)b)->ino;
    return x < y ? -1 : x > y;
}

static int names_sorted;

static NameRec *name_for(u32 ino)
{
    if (!names_sorted) { qsort(names, nnames, sizeof(NameRec), cmp_name_ino); names_sorted = 1; }
    long lo = 0, hi = (long)nnames - 1, at = -1;
    while (lo <= hi) {
        long mid = (lo + hi) / 2;
        if (names[mid].ino >= ino) { if (names[mid].ino == ino) at = mid; hi = mid - 1; } else lo = mid + 1;
    }
    if (at < 0) return NULL;
    NameRec *best = NULL;
    for (size_t i = (size_t)at; i < nnames && names[i].ino == ino; i++) {
        if (!best || names[i].score > best->score || (names[i].score == best->score && names[i].seq > best->seq)) best = &names[i];
    }
    return best;
}

/* 경로 만들기. 지워진 폴더는 이름 뒤에 (삭제된 폴더) 를 붙인다. clean 은 표시 없이 */
static int build_path(u32 ino, char *out, size_t outsz, int clean)
{
    char parts[64][256]; int np = 0;
    u32 cur = ino;
    for (int depth = 0; depth < 64; depth++) {
        const char *live = live_dir_path(cur);
        if (live && cur != ino) {
            snprintf(out, outsz, "%s", live);
            for (int i = np - 1; i >= 0; i--) { strncat(out, "/", outsz - strlen(out) - 1); strncat(out, parts[i], outsz - strlen(out) - 1); }
            return 1;
        }
        NameRec *n = name_for(cur);
        if (!n) break;
        if (cur != ino && !clean) snprintf(parts[np], sizeof parts[np], "%s(deleted dir)", n->name);
        else snprintf(parts[np], sizeof parts[np], "%s", n->name);
        np++;
        cur = n->parent;
    }
    if (np == 0) { snprintf(out, outsz, "<unknown name>"); return 0; }
    snprintf(out, outsz, "<unknown path>");
    for (int i = np - 1; i >= 0; i--) { strncat(out, "/", outsz - strlen(out) - 1); strncat(out, parts[i], outsz - strlen(out) - 1); }
    return 0;
}

/* ---- 복구 ---------------------------------------------------------------- */

typedef struct { u64 total, used; } CountCtx;
static void count_fn(void *ctx, u64 l, u64 p, u32 len, int uninit)
{
    (void)l; (void)uninit;
    CountCtx *c = ctx;
    for (u32 i = 0; i < len; i++) { c->total++; if (block_in_use(p + i)) c->used++; }
}

static u64 cand_size(const Cand *c)
{
    return c->inode ? (le32(c->inode + 0x4) | (u64)le32(c->inode + 0x6C) << 32) : 0;
}

static const char *chance(const Cand *c, char *buf, size_t n)
{
    if (!c->inode) return "No location data";
    if (le32(c->inode + 0x20) & EXT4_INLINE_FL) return "High (inline data)";
    if (cand_size(c) == 0) return "Empty file";
    if (c->nblocks == 0) return "No location data";
    if (c->used_blocks == 0) return "High";
    snprintf(buf, n, "Partly overwritten %llu%%", (unsigned long long)(c->used_blocks * 100 / c->nblocks));
    return buf;
}

typedef struct { int fd; u64 size; u8 *buf; int nonzero; } WriteCtx;
static void write_fn(void *ctx, u64 l, u64 p, u32 len, int uninit)
{
    WriteCtx *w = ctx;
    if (uninit) return;
    for (u32 i = 0; i < len; i++) {
        u64 off = (l + i) * bs;
        if (off >= w->size) return;
        read_block(p + i, w->buf);
        u64 n = w->size - off < bs ? w->size - off : bs;
        for (u64 k = 0; k < n && !w->nonzero; k++) if (w->buf[k]) w->nonzero = 1;
        if (pwrite(w->fd, w->buf, (size_t)n, (off_t)off) < 0) fail("Write failed: %s", strerror(errno));
    }
}

static void safe_name(const char *in, char *out, size_t n)
{
    size_t j = 0;
    for (size_t i = 0; in[i] && j + 1 < n; i++) out[j++] = in[i] == '/' ? '_' : in[i];
    out[j] = 0;
}

/* 폴더를 상위부터 차례로 만든다. 새로 만든 폴더는 uid/gid 로 소유자를 맞춘다 (uid < 0 이면 그대로) */
static void mkdir_p(const char *dir, long uid, long gid)
{
    char p[9100];
    snprintf(p, sizeof p, "%s", dir);
    for (char *s = p + 1; ; s++) {
        if (*s == '/' || *s == 0) {
            char save = *s; *s = 0;
            if (mkdir(p, 0755) == 0 && uid >= 0) { if (chown(p, (uid_t)uid, (gid_t)gid)) { /* root 가 아니면 무시 */ } }
            *s = save;
            if (!save) break;
        }
    }
}

/* dest 가 있으면 그 경로(폴더 구조 유지)에, 없으면 outdir/아이노드_이름 으로 저장 */
static int recover_one(Cand *c, const char *outdir, const char *dest, char *msg, size_t msgsz, char *outpath, size_t outsz)
{
    if (!c->inode) { snprintf(msg, msgsz, "failed: no location data in the journal (try --carve)"); return 0; }
    if (c->is_dir) { snprintf(msg, msgsz, "skipped: directory"); return 0; }
    NameRec *nr = name_for(c->ino);
    char nm[300], fn[9100];
    safe_name(nr ? nr->name : "unknown", nm, sizeof nm);
    int fd;
    if (dest) {
        char parent[9100]; snprintf(parent, sizeof parent, "%s", dest);
        char *sl = strrchr(parent, '/'); if (sl && sl != parent) { *sl = 0; mkdir_p(parent, -1, -1); }
        snprintf(fn, sizeof fn, "%s", dest);
        fd = open(fn, O_WRONLY | O_CREAT | O_EXCL, 0644);
        for (int k = 2; fd < 0 && errno == EEXIST && k < 1000; k++) {
            snprintf(fn, sizeof fn, "%s.%d", dest, k);
            fd = open(fn, O_WRONLY | O_CREAT | O_EXCL, 0644);
        }
    } else {
        snprintf(fn, sizeof fn, "%s/%u_%s", outdir, c->ino, nm);
        fd = open(fn, O_WRONLY | O_CREAT | O_EXCL, 0644);
        /* 전에 복구한 같은 이름이 있으면 번호를 붙인다 */
        for (int k = 2; fd < 0 && errno == EEXIST && k < 1000; k++) {
            snprintf(fn, sizeof fn, "%s/%u_%d_%s", outdir, c->ino, k, nm);
            fd = open(fn, O_WRONLY | O_CREAT | O_EXCL, 0644);
        }
    }
    if (outpath) snprintf(outpath, outsz, "%s", fn);
    if (fd < 0) { snprintf(msg, msgsz, "failed: cannot create %s (%s)", fn, strerror(errno)); return 0; }

    u64 size = cand_size(c);
    WriteCtx w = { fd, size, xmalloc(bs), 0 };
    if (le32(c->inode + 0x20) & EXT4_INLINE_FL) {
        u64 n = size < 60 ? size : 60;
        if (pwrite(fd, c->inode + 0x28, (size_t)n, 0) < 0) fail("Write failed: %s", strerror(errno));
        for (u64 k = 0; k < n; k++) if (c->inode[0x28 + k]) w.nonzero = 1;
    } else {
        walk_blocks(c->inode, write_fn, &w);
    }
    if (ftruncate(fd, (off_t)size) < 0) fail("Write failed: %s", strerror(errno));
    close(fd);
    free(w.buf);
    const char *base = strrchr(fn, '/') + 1;
    if (size && !w.nonzero)
        snprintf(msg, msgsz, "recovered, but the content is all zeros - probably wiped or overwritten: %s", base);
    else if (c->used_blocks)
        snprintf(msg, msgsz, "recovered, but %llu/%llu blocks are now used by other files - content may be mixed: %s",
                 (unsigned long long)c->used_blocks, (unsigned long long)c->nblocks, base);
    else
        snprintf(msg, msgsz, "recovered: %s", base);
    return 1;
}

/* ---- 카빙 (위치 정보가 없을 때 빈 블록에서 파일 머리 찾기) ------------------- */

/* 버퍼 안에서 파일 끝을 찾으면 길이, 더 읽어야 하면 0, 아니면 -1 */
static long jpeg_end(const u8 *b, size_t n)
{
    size_t p = 2;
    for (;;) {
        if (p + 4 > n) return 0;
        if (b[p] != 0xFF) return -1;
        while (p < n && b[p] == 0xFF) p++;
        if (p + 3 > n) return 0;
        u8 m = b[p]; p++;
        if (m == 0xD9) return (long)p;
        if ((m >= 0xD0 && m <= 0xD7) || m == 0x01) continue;
        u16 len = be16(b + p);
        if (len < 2) return -1;
        p += len;
        if (m == 0xDA) {
            for (;;) {
                if (p + 2 > n) return 0;
                if (b[p] == 0xFF) {
                    u8 nb = b[p + 1];
                    if (nb == 0x00 || (nb >= 0xD0 && nb <= 0xD7)) { p += 2; continue; }
                    if (nb == 0xFF) { p++; continue; }
                    break;
                }
                p++;
            }
        }
    }
}

static long png_end(const u8 *b, size_t n)
{
    size_t p = 8;
    for (;;) {
        if (p + 12 > n) return 0;
        u32 len = be32(b + p);
        if (len > 0x7FFFFFFF) return -1;
        int iend = memcmp(b + p + 4, "IEND", 4) == 0;
        for (int i = 4; i < 8; i++) { u8 c = b[p + i]; if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) return -1; }
        p += 12 + (size_t)len;
        if (iend) return p <= n ? (long)p : 0;
    }
}

static long pdf_end(const u8 *b, size_t n)
{
    for (size_t p = 5; p + 5 <= n; p++) {
        if (memcmp(b + p, "%%EOF", 5)) continue;
        size_t e = p + 5;
        while (e < n && (b[e] == '\r' || b[e] == '\n')) e++;
        /* 증분 저장된 PDF 는 %%EOF 가 여러 번 나온다. 블록 끝까지 0 이면 진짜 끝으로 본다 */
        size_t blk_end = ((e + bs - 1) / bs) * bs;
        if (blk_end > n) return 0;
        int zeros = 1;
        for (size_t k = e; k < blk_end; k++) if (b[k]) { zeros = 0; break; }
        if (zeros) return (long)e;
    }
    return 0;
}

static long zip_end(const u8 *b, size_t n)
{
    for (size_t p = 4; p + 22 <= n; p++) {
        if (memcmp(b + p, "PK\x05\x06", 4)) continue;
        u32 cd_size = le32(b + p + 12), cd_off = le32(b + p + 16);
        u16 clen = le16(b + p + 20);
        if ((u64)cd_off + cd_size != p) continue;
        if (p + 22 + clen > n) return 0;
        return (long)(p + 22 + clen);
    }
    return 0;
}

typedef struct { const char *ext; const u8 *sig; int siglen; long (*end)(const u8 *, size_t); } Carver;
static const Carver carvers[] = {
    { "jpg", (const u8 *)"\xFF\xD8\xFF", 3, jpeg_end },
    { "png", (const u8 *)"\x89PNG\r\n\x1a\n", 8, png_end },
    { "pdf", (const u8 *)"%PDF-", 5, pdf_end },
    { "zip", (const u8 *)"PK\x03\x04", 4, zip_end },
};

static int do_carve(const char *outdir, u64 maxsize)
{
    u8 *blk = xmalloc(bs);
    size_t cap = 1 << 20; u8 *buf = xmalloc(cap);
    int found = 0;
    int tty = isatty(2);
    for (u64 b = first_data_block; b < blocks_count; b++) {
        if (tty && (b & 0xFFFF) == 0) fprintf(stderr, "\r  Scanning free blocks %3llu%%", (unsigned long long)(b * 100 / blocks_count));
        if (block_in_use(b)) continue;
        read_block(b, blk);
        const Carver *cv = NULL;
        for (size_t k = 0; k < sizeof carvers / sizeof *carvers; k++)
            if (!memcmp(blk, carvers[k].sig, (size_t)carvers[k].siglen)) { cv = &carvers[k]; break; }
        if (!cv) continue;

        size_t len = 0; u64 nb = b; long end = 0;
        while (len + bs <= maxsize) {
            if (nb != b && (nb >= blocks_count || block_in_use(nb))) break;   /* 빈 블록이 끊기면 멈춤 */
            if (len + bs > cap) { cap *= 2; buf = xrealloc(buf, cap); }
            if (nb == b) memcpy(buf, blk, bs); else read_block(nb, buf + len);
            len += bs; nb++;
            end = cv->end(buf, len);
            if (end != 0) break;
        }
        if (end <= 0) continue;
        char fn[4600];
        snprintf(fn, sizeof fn, "%s/carve_%llu.%s", outdir, (unsigned long long)b, cv->ext);
        int fd = open(fn, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) continue;
        if (write(fd, buf, (size_t)end) < 0) fail("Write failed: %s", strerror(errno));
        close(fd);
        found++;
        if (tty) fprintf(stderr, "\r                          \r");
        cprintf(C_GREEN, "[+]"); printf(" block %-12llu %-4s %10ld bytes -> ", (unsigned long long)b, cv->ext, end);
        cprintf(C_DIM, "%s\n", strrchr(fn, '/') + 1);
        b += (u64)((end + bs - 1) / bs) - 1;
    }
    if (tty) fprintf(stderr, "\r                          \r");
    free(blk); free(buf);
    return found;
}

/* ---- 원본 해석 (장치 / 이미지 / 지운 파일 경로) -------------------------------- */

static char g_source[4096], g_pathfilter[4096], g_mount[4096];

/* /proc/self/mountinfo 에서 경로를 담고 있는 ext 계열 마운트를 찾는다 */
static int resolve_deleted_path(const char *path)
{
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f) return 0;
    char line[8192], best_mp[4096] = "", best_dev[4096] = "";
    size_t best_len = 0;
    while (fgets(line, sizeof line, f)) {
        char *sep = strstr(line, " - ");
        if (!sep) continue;
        char mp[4096], fstype[64], dev[4096];
        if (sscanf(line, "%*s %*s %*s %*s %4095s", mp) != 1) continue;
        if (sscanf(sep + 3, "%63s %4095s", fstype, dev) != 2) continue;
        if (strncmp(fstype, "ext", 3)) continue;
        size_t l = strlen(mp);
        int match = strcmp(mp, "/") == 0 || (strncmp(path, mp, l) == 0 && (path[l] == '/' || path[l] == 0));
        if (match && (l > best_len || !best_mp[0])) { best_len = l; strcpy(best_mp, mp); strcpy(best_dev, dev); }
    }
    fclose(f);
    if (!best_mp[0]) return 0;
    snprintf(g_source, sizeof g_source, "%s", best_dev);
    snprintf(g_mount, sizeof g_mount, "%s", strcmp(best_mp, "/") ? best_mp : "");
    const char *rel = strcmp(best_mp, "/") == 0 ? path : path + best_len;
    snprintf(g_pathfilter, sizeof g_pathfilter, "%s", rel[0] ? rel : "/");
    return 1;
}

/* ---- 화면 ---------------------------------------------------------------- */

/* 펭귄 그림과 색 마스크 (w 밝은 흰색, c 청록, y 노랑) */
static const char *TUX[7] = {
    "    .--.    ", "   |o_o |   ", "   |:_/ |   ", "  //   \\ \\  ",
    " (|     | ) ", "/'\\_   _/`\\ ", "\\___)=(___/ ",
};
static const char *TUXM[7] = {
    "wwwwwwwwwwww", "wwwwcycwwwww", "wwwwwyywwwww", "wwwwwwwwwwww",
    "wwwwwwwwwwww", "yyyyyyyyyyyy", "yyyyyyyyyyyy",
};

static void paint(const char *s, const char *m)
{
    for (int i = 0; s[i]; i++) {
        char ch[2] = { s[i], 0 };
        const char *code = m[i] == 'c' ? C_FROST : m[i] == 'y' ? C_YELLOW : C_BRIGHT;
        if (s[i] == ' ') putchar(' '); else cput(code, ch);
    }
}

static void info(const char *key, const char *code, const char *val)
{
    cput(C_BLUE, key); cput(C_DIM, " : "); cput(code, val);
}

static void banner(void)
{
    if (!isatty(1)) { printf("Ext4Recover v" VERSION " - Made by Jyle2.kr - (c) 2026 Jylees\n\n"); return; }
    int root = geteuid() == 0;
    printf("\n");
    for (int i = 0; i < 7; i++) {
        printf("  "); paint(TUX[i], TUXM[i]); printf("   ");
        switch (i) {
        case 0: cput(C_FROST, "ext4recover"); cput(C_DIM, " v" VERSION); break;
        case 1: cput(C_DIM, "──────────────────────────────────"); break;
        case 2: info("Tool  ", "0", "ext4 deleted file recovery"); break;
        case 3: info("Engine", "0", "journal · extent · carving"); break;
        case 4: info("Author", C_BRIGHT, "Jyle2.kr"); break;
        case 5: info("Repo  ", "0", "github.com/Jylees/Ext4Recover"); break;
        case 6: cput(C_BLUE, "Status"); cput(C_DIM, " : ");
                if (root) { cput(C_GREEN, "[+]"); printf(" root"); }
                else { cput(C_YELLOW, "[!]"); cput(C_DIM, " not root - sudo needed to read devices"); }
                break;
        }
        printf("\n");
    }
    printf("  %12s   ", "");
    const char *bar[8] = { C_RED, C_ORANGE, C_YELLOW, C_GREEN, C_FROST, C_BLUE, C_PURPLE, C_BRIGHT };
    for (int i = 0; i < 8; i++) cput(bar[i], "███");
    printf("\n\n");
}

/* 그냥 실행했을 때: 꼭 필요한 것만 */
static void short_usage(void)
{
    printf("  "); cput(C_BLUE, "Usage  "); printf("  sudo ext4recover "); cput(C_FROST, "<deleted file path>");
    cput(C_DIM, "    find and recover it"); printf("\n");
    printf("           sudo ext4recover "); cput(C_FROST, "<folder path>");
    cput(C_DIM, "          everything deleted under it"); printf("\n");
    printf("           sudo ext4recover "); cput(C_FROST, "<device or image>");
    cput(C_DIM, "      list, then pick what to recover"); printf("\n");
    printf("  "); cput(C_BLUE, "Example"); printf("  sudo ext4recover /home/me/test.txt\n");
    printf("  "); cput(C_BLUE, "Help   "); printf("  ext4recover --help\n\n");
}

static void usage(void)
{
    printf(
"The source is only read. Recovered files are saved to a different file system.\n"
"\n"
"Usage:\n"
"  ext4recover <source> [options]\n"
"\n"
"  source          Full path of the deleted file (e.g. /home/me/test.txt), a device\n"
"                  (e.g. /dev/sdb1) or an ext4 image file. Reading a device needs sudo.\n"
"\n"
"  With a file path, the file is found and recovered right away, then you are asked\n"
"  whether to put it back where it was.\n"
"  With a folder (existing or deleted), every deleted file under it is recovered\n"
"  with its folder structure, and you are asked whether to put them all back.\n"
"  With a device or image, the list is shown and you are asked which inodes to recover.\n"
"  Without --out, files are saved to /dev/shm/ext4recover (a RAM disk).\n"
"\n"
"Options:\n"
"  --out <dir>     Where to save recovered files (must be another file system)\n"
"  --name <text>   Only files whose name contains this text (case-insensitive)\n"
"  --path <path>   Only deleted files at this path inside the file system\n"
"  --limit <n>     Show at most n rows (default 200, 0 = all)\n"
"  --all           Also list deleted inodes with no location data in the journal\n"
"  --recover <n>   Recover these inode numbers without asking (comma-separated)\n"
"  --recover-all   Recover every match without asking\n"
"  --carve         No location data: scan free blocks for JPEG/PNG/PDF/ZIP (needs --out)\n"
"\n"
"Examples:\n"
"  sudo ext4recover /home/me/test.txt                      (find and recover)\n"
"  sudo ext4recover /home/me/docs                          (everything deleted under docs)\n"
"  sudo ext4recover /dev/sdb1                              (list and pick)\n"
"  sudo ext4recover /dev/sdb1 --name .jpg --out /mnt/usb/rec\n"
"  sudo ext4recover /dev/sdb1 --carve --out /mnt/usb/rec\n"
"\n"
"* Run it as soon as possible after the deletion, before more data is written.\n");
}

static int ci_contains(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++) if (strncasecmp(hay, needle, n) == 0) return 1;
    return !n;
}

static int ci_equal_path(const char *a, const char *b) { return strcasecmp(a, b) == 0; }

static int cmp_cand(const void *a, const void *b)
{
    const Cand *x = a, *y = b;
    if (x->dtime != y->dtime) return x->dtime < y->dtime ? 1 : -1;
    return x->ino < y->ino ? -1 : x->ino > y->ino;
}

static void fmt_time(u32 t, char *out, size_t n)
{
    if (!t) { snprintf(out, n, "-"); return; }
    time_t tt = t; struct tm tm; localtime_r(&tt, &tm);
    strftime(out, n, "%Y-%m-%d %H:%M", &tm);
}

static void fmt_num(u64 v, char *out, size_t n)
{
    char tmp[32]; snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)v);
    int len = (int)strlen(tmp), j = 0;
    for (int i = 0; i < len && j + 2 < (int)n; i++) { out[j++] = tmp[i]; if ((len - i - 1) % 3 == 0 && i != len - 1) out[j++] = ','; }
    out[j] = 0;
}

static void print_list(Cand **list, size_t n, long limit, int hint)
{
    if (!n) {
        printf("No matching deleted file found. Common reasons:\n");
        cput(C_DIM, "  - Deleted within ~30 s of creation: the content was never written to disk\n");
        cput(C_DIM, "  - Deleted in a file manager: it is in the trash (~/.local/share/Trash/files)\n");
        cput(C_DIM, "  - Deleted long ago: the journal may have been overwritten. For photos/PDF/ZIP try --carve\n");
        return;
    }
    printf("\n");
    cpad(C_BRIGHT, "Inode", 10); printf(" "); cpad(C_BRIGHT, "Size", 14); printf(" ");
    cpad(C_BRIGHT, "Deleted", 16); printf(" "); cpad(C_BRIGHT, "Recoverable", 24); printf(" "); cput(C_BRIGHT, "Path"); printf("\n");
    size_t shown = 0;
    for (size_t i = 0; i < n; i++) {
        if (limit > 0 && (long)shown >= limit) break;
        Cand *c = list[i];
        char num[16], sz[32], when[32], chb[64];
        snprintf(num, sizeof num, "%u", c->ino);
        if (c->inode) fmt_num(cand_size(c), sz, sizeof sz); else snprintf(sz, sizeof sz, "?");
        fmt_time(c->dtime, when, sizeof when);
        const char *ch = chance(c, chb, sizeof chb);
        const char *tone = !strncmp(ch, "High", 4) ? C_GREEN : !strncmp(ch, "Partly", 6) ? C_YELLOW : C_DIM;
        cpad(C_FROST, num, 10); printf(" ");
        for (int k = disp_width(sz); k < 14; k++) putchar(' ');
        printf("%s ", sz);
        cpad(C_DIM, when, 16); printf(" "); cpad(tone, ch, 24); printf(" %s%s\n", c->path, c->is_dir ? "/" : "");
        shown++;
    }
    printf("\n");
    cprintf(C_BRIGHT, "Total %zu", n);
    if (limit > 0 && (long)n > limit) printf(" (showing %ld, --limit 0 for all)", limit);
    if (hint) { printf(". Recover: "); cput(C_FROST, "--recover <inode>"); }
    printf("\n");
}

/* --out 이 없을 때 저장할 곳: 메모리 임시 공간 */
static const char *auto_outdir(dev_t srcdev)
{
    static const char *dir = "/dev/shm/ext4recover";
    struct stat s;
    if (stat("/dev/shm", &s) || !S_ISDIR(s.st_mode) || (srcdev && s.st_dev == srcdev))
        fail("Could not pick a save location. Use --out with a folder on another disk (USB etc.)");
    mkdir(dir, 0700);
    if (stat(dir, &s) || !S_ISDIR(s.st_mode)) fail("Cannot create output folder: %s", dir);
    return dir;
}

static int ask_yes(const char *q)
{
    char line[64];
    printf("%s", q); fflush(stdout);
    if (!fgets(line, sizeof line, stdin)) return 0;
    return line[0] == '\n' || line[0] == 'y' || line[0] == 'Y';
}

/* 복구한 파일을 원래 자리로 복사하고 권한, 소유자, 시각을 되살린다 */
static int restore_to(const char *from, const char *to, const u8 *in)
{
    int s = open(from, O_RDONLY);
    if (s < 0) return 0;
    int d = open(to, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (d < 0) { close(s); return 0; }
    char buf[1 << 16]; ssize_t r;
    while ((r = read(s, buf, sizeof buf)) > 0)
        if (write(d, buf, (size_t)r) != r) { close(s); close(d); unlink(to); return 0; }
    close(s);
    u32 uid = le16(in + 0x2) | (u32)le16(in + 0x78) << 16;
    u32 gid = le16(in + 0x18) | (u32)le16(in + 0x7A) << 16;
    if (fchown(d, uid, gid)) { /* root 가 아니면 소유자는 못 바꿈 */ }
    fchmod(d, le16(in) & 07777);
    struct timespec ts[2] = { { le32(in + 0x08), 0 }, { le32(in + 0x10), 0 } };
    futimens(d, ts);
    close(d);
    return r == 0;
}

/* ---- main ---------------------------------------------------------------- */

int main(int argc, char **argv)
{
    g_color = isatty(1) && !getenv("NO_COLOR") && (!getenv("TERM") || strcmp(getenv("TERM"), "dumb"));
    banner();
    if (argc < 2) { short_usage(); return 2; }
    if (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) { usage(); return 0; }

    const char *src = argv[1], *namef = NULL, *outdir = NULL, *recover = NULL;
    long limit = 200; int recover_all = 0, carve = 0, show_all = 0;
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        int more = i + 1 < argc;
        if (!strcmp(a, "--name") && more) namef = argv[++i];
        else if (!strcmp(a, "--path") && more) snprintf(g_pathfilter, sizeof g_pathfilter, "%s", argv[++i]);
        else if (!strcmp(a, "--limit") && more) limit = atol(argv[++i]);
        else if (!strcmp(a, "--recover") && more) recover = argv[++i];
        else if (!strcmp(a, "--recover-all")) recover_all = 1;
        else if (!strcmp(a, "--carve")) carve = 1;
        else if (!strcmp(a, "--all")) show_all = 1;
        else if (!strcmp(a, "--out") && more) outdir = argv[++i];
        else fail("Unknown option: %s (see --help)", a);
    }

    struct stat st;
    int path_mode = 0;
    /* 끝의 / 는 떼고, 상대 경로는 절대 경로로 */
    static char srcbuf[8200];
    struct stat pre;
    int is_img = stat(src, &pre) == 0 && (S_ISREG(pre.st_mode) || S_ISBLK(pre.st_mode));
    if (src[0] != '/' && !is_img) {
        char cwd[4096];
        if (getcwd(cwd, sizeof cwd)) { snprintf(srcbuf, sizeof srcbuf, "%s/%s", strcmp(cwd, "/") ? cwd : "", src); src = srcbuf; }
    }
    if (src != srcbuf) { snprintf(srcbuf, sizeof srcbuf, "%s", src); src = srcbuf; }
    for (size_t l = strlen(srcbuf); l > 1 && srcbuf[l - 1] == '/'; l--) srcbuf[l - 1] = 0;
    int st_ok = stat(src, &st) == 0, st_err = errno;
    int src_is_dir = st_ok && S_ISDIR(st.st_mode);
    if (st_ok && (S_ISBLK(st.st_mode) || S_ISREG(st.st_mode))) {
        snprintf(g_source, sizeof g_source, "%s", src);
    } else if (!st_ok && st_err == EACCES) {
        fail("Permission denied reading %s. Run with sudo", src);
    } else if (src[0] == '/') {
        if (!resolve_deleted_path(src)) fail("No mounted ext2/3/4 file system contains %s", src);
        path_mode = 1;
        printf("Looking for: %s%s  (device %s, path %s)\n", src, src_is_dir ? "/ (folder)" : "", g_source, g_pathfilter);
    } else fail("Cannot open source: %s", src);

    g_fd = -1;
    if (stat(g_source, &st) == 0 && S_ISBLK(st.st_mode)) {
        g_fd = open(g_source, O_RDONLY | O_DIRECT);
        if (g_fd >= 0) g_direct = 1;
    }
    if (g_fd < 0) g_fd = open(g_source, O_RDONLY);
    if (g_fd < 0) {
        if (errno == EACCES) fail("Permission denied reading %s. Run with sudo", g_source);
        fail("Cannot open %s: %s", g_source, strerror(errno));
    }
    struct stat sst; fstat(g_fd, &sst);
    /* 방금 지운 파일은 삭제 기록이 아직 메모리에만 있다. 저널에 먼저 쓰게 한다 */
    if (S_ISBLK(sst.st_mode)) sync();

    if (carve && !outdir) fail("--carve needs --out");
    if (outdir) {
        mkdir(outdir, 0755);
        struct stat ost;
        if (stat(outdir, &ost) || !S_ISDIR(ost.st_mode)) fail("Cannot create output folder: %s", outdir);
        dev_t srcdev = S_ISBLK(sst.st_mode) ? sst.st_rdev : 0;
        if (srcdev && ost.st_dev == srcdev)
            fail("Saving to the same file system as the source could overwrite deleted data. Use --out with a folder on another disk/USB");
    }

    open_fs();
    build_itable_index();
    printf("ext4: block %u bytes, inode %u bytes, %u groups\n", bs, isize, ngroups);

    if (carve) {
        scan_journal();
        build_journal_index();
        printf("Scanning free blocks for file headers (large disks take a while)...\n");
        int n = do_carve(outdir, 256u << 20);
        printf("\n"); cprintf(C_BRIGHT, "Carved %d files to: ", n); printf("%s\n", outdir);
        cprintf(C_DIM, "* Carving does not know file names. Fragmented files may be broken after the first fragment.\n");
        return 0;
    }

    printf("Reading pre-deletion records from the journal...\n");
    scan_journal();
    build_journal_index();
    collect_from_journal();
    if (show_all) collect_all_deleted();
    collect_names();

    Cand **list = xmalloc(sizeof(Cand *) * (ncands + 1));
    size_t n = 0;
    for (size_t i = 0; i < ncands; i++) {
        Cand *c = &cands[i];
        c->path_known = build_path(c->ino, c->path, sizeof c->path, 0);
        if (c->inode) { CountCtx cc = { 0, 0 }; walk_blocks(c->inode, count_fn, &cc); c->nblocks = cc.total; c->used_blocks = cc.used; }
        NameRec *nr = name_for(c->ino);
        if (namef && !(nr && ci_contains(nr->name, namef))) continue;
        list[n++] = c;
    }
    /* 최근에 지운 것부터 */
    for (size_t i = 1; i < n; i++) {
        Cand *k = list[i]; size_t j = i;
        while (j > 0 && cmp_cand(list[j - 1], k) > 0) { list[j] = list[j - 1]; j--; }
        list[j] = k;
    }

    int interactive = isatty(0) && isatty(1);
    int exact_path = 0, dir_mode = 0;
    if (g_pathfilter[0]) {
        size_t m = 0, flen = strlen(g_pathfilter);
        int root = strcmp(g_pathfilter, "/") == 0, file_hit = 0;
        for (size_t i = 0; i < n; i++) {
            char clean[4096]; build_path(list[i]->ino, clean, sizeof clean, 1);
            if (ci_equal_path(clean, g_pathfilter)) { list[m++] = list[i]; if (!list[i]->is_dir) file_hit = 1; }
        }
        /* 같은 경로의 파일이 없으면 폴더로 보고 그 아래 파일을 전부 모은다 */
        if (!file_hit) {
            m = 0;
            for (size_t i = 0; i < n; i++) {
                if (list[i]->is_dir) continue;
                char clean[4096]; build_path(list[i]->ino, clean, sizeof clean, 1);
                if (clean[0] != '/') continue;
                if (root || (!strncasecmp(clean, g_pathfilter, flen) && clean[flen] == '/')) list[m++] = list[i];
            }
            if (m) {
                dir_mode = 1;
                printf("Folder mode: %zu deleted file(s) under %s\n", m, g_pathfilter);
            }
        }
        if (m == 0 && src_is_dir) {
            printf("No deleted files found under this folder.\n");
            print_list(list, 0, limit, 0);
            return 0;
        }
        if (m == 0) {
            const char *base = strrchr(g_pathfilter, '/'); base = base ? base + 1 : g_pathfilter;
            printf("No deleted file matches this exact path.\n");
            size_t k = 0;
            for (size_t i = 0; i < n; i++) { NameRec *nr = name_for(list[i]->ino); if (nr && !strcasecmp(nr->name, base)) list[k++] = list[i]; }
            if (k) printf("Showing deleted files with the same name instead.\n");
            if (!k || !interactive || recover || recover_all) { print_list(list, k, limit, k > 0); return 0; }
            n = k;
        } else {
            n = m;
            if (path_mode && !recover) { recover_all = 1; exact_path = 1; }
        }
    }

    if (!recover && !recover_all) {
        print_list(list, n, limit, !interactive);
        if (!interactive || !n) return 0;
        static char pick[1024];
        printf("\n"); cput(C_FROST, "?"); printf(" Inode numbers to recover (comma-separated, a = all, Enter = quit): "); fflush(stdout);
        if (!fgets(pick, sizeof pick, stdin)) return 0;
        pick[strcspn(pick, "\r\n")] = 0;
        for (char *p = pick; *p; p++) if (*p == ' ') *p = ',';
        if (!pick[0]) return 0;
        if (!strcasecmp(pick, "a")) recover_all = 1; else recover = pick;
    }
    int auto_dir = !outdir;
    if (auto_dir) outdir = auto_outdir(S_ISBLK(sst.st_mode) ? sst.st_rdev : 0);

    Cand **targets = xmalloc(sizeof(Cand *) * (n + 64));
    size_t nt = 0;
    if (recover_all) { for (size_t i = 0; i < n; i++) if (!list[i]->is_dir) targets[nt++] = list[i]; }
    else {
        char *dup = strdup(recover);
        for (char *tok = strtok(dup, ","); tok; tok = strtok(NULL, ",")) {
            u32 ino = (u32)strtoul(tok, NULL, 10);
            Cand *c = get_cand(ino, 0);
            if (!c) { cput(C_YELLOW, "[!]"); printf(" inode %u: no deleted file record found.\n", ino); continue; }
            targets[nt++] = c;
        }
        free(dup);
    }
    if (!nt) { printf("Nothing to recover.\n"); return 2; }

    /* 저장할 자리가 모자라면 미리 멈춘다 */
    u64 need = 0;
    for (size_t i = 0; i < nt; i++) need += cand_size(targets[i]);
    struct statvfs vf;
    if (statvfs(outdir, &vf) == 0 && need > (u64)vf.f_bavail * vf.f_frsize)
        fail("Not enough free space in %s (%llu MB needed). Use --out with a folder on another disk (USB etc.)",
             outdir, (unsigned long long)(need >> 20) + 1);

    int ok = 0, last_good = 0;
    char last_out[9100] = "";
    char (*outs)[9100] = xmalloc(sizeof *outs * nt);
    int *goods = xmalloc(sizeof(int) * nt);
    /* 폴더 모드: outdir/<폴더 이름>/<하위 경로> 로 폴더 구조를 그대로 살린다 */
    char tree[4600] = "";
    if (dir_mode) {
        const char *b = strrchr(g_pathfilter, '/');
        b = b && b[1] ? b + 1 : "root";
        snprintf(tree, sizeof tree, "%s/%s", outdir, b);
        for (int k = 2; access(tree, F_OK) == 0 && k < 1000; k++) snprintf(tree, sizeof tree, "%s/%s.%d", outdir, b, k);
    }
    if (exact_path || dir_mode) printf("\n");
    size_t flen = strlen(g_pathfilter);
    if (!strcmp(g_pathfilter, "/")) flen = 0;
    for (size_t i = 0; i < nt; i++) {
        char msg[10000], dest[9000];
        const char *dp = NULL;
        if (dir_mode) {
            char clean[4096]; build_path(targets[i]->ino, clean, sizeof clean, 1);
            snprintf(dest, sizeof dest, "%s%s", tree, clean + flen);
            dp = dest;
        }
        int saved = recover_one(targets[i], outdir, dp, msg, sizeof msg, last_out, sizeof last_out);
        int good = saved && !strstr(msg, "all zeros") && !strstr(msg, "may be mixed");
        snprintf(outs[i], sizeof outs[i], "%s", saved ? last_out : "");
        goods[i] = good;
        cput(good ? C_GREEN : C_YELLOW, good ? "[+]" : "[!]");
        printf(" inode %u %s -> ", targets[i]->ino, targets[i]->path);
        cput(good ? C_GREEN : C_YELLOW, msg); printf("\n");
        ok += saved; last_good = good;
    }
    printf("\n"); cprintf(C_BRIGHT, "Saved %d of %zu to: ", ok, nt); printf("%s\n", dir_mode ? tree : outdir);
    if (auto_dir && ok) cprintf(C_DIM, "* This is a RAM disk and is cleared on reboot. Move the files you need somewhere else.\n");
    cprintf(C_DIM, "* Open the files to check them: other data may have overwritten parts.\n");

    /* 경로로 찾은 파일 하나를 제대로 건졌으면 원래 자리에 되돌릴지 묻는다 */
    struct stat dst;
    if (exact_path && interactive && nt == 1 && last_good && stat(src, &dst) != 0) {
        printf("\n");
        if (ask_yes("Put it back where it was? [Y/n] ")) {
            if (restore_to(last_out, src, targets[0]->inode)) { cput(C_GREEN, "[+]"); printf(" Restored to: %s\n", src); }
            else { cput(C_YELLOW, "[!]"); printf(" Could not put it back (%s). Recovered copy: %s\n", strerror(errno), last_out); }
        }
    }

    /* 폴더 모드: 제대로 건진 파일들을 원래 자리에 한꺼번에 되돌릴지 묻는다 */
    int ngood = 0;
    for (size_t i = 0; i < nt; i++) ngood += goods[i];
    if (dir_mode && path_mode && interactive && ngood) {
        char q[128];
        snprintf(q, sizeof q, "Put %d file(s) back where they were? [Y/n] ", ngood);
        printf("\n");
        if (ask_yes(q)) {
            int put = 0, skip = 0, err = 0;
            for (size_t i = 0; i < nt; i++) {
                if (!goods[i]) continue;
                char clean[4096], orig[9000], parent[9000];
                build_path(targets[i]->ino, clean, sizeof clean, 1);
                snprintf(orig, sizeof orig, "%s%s", g_mount, clean);
                struct stat es;
                if (stat(orig, &es) == 0) { skip++; continue; }   /* 이미 같은 이름이 있으면 건드리지 않음 */
                const u8 *in = targets[i]->inode;
                long uid = le16(in + 0x2) | (long)le16(in + 0x78) << 16, gid = le16(in + 0x18) | (long)le16(in + 0x7A) << 16;
                snprintf(parent, sizeof parent, "%s", orig);
                char *sl = strrchr(parent, '/'); if (sl && sl != parent) { *sl = 0; mkdir_p(parent, uid, gid); }
                if (restore_to(outs[i], orig, in)) put++; else { err++; cput(C_YELLOW, "[!]"); printf(" could not put back %s (%s)\n", orig, strerror(errno)); }
            }
            cput(C_GREEN, "[+]"); printf(" Put back %d file(s) under %s%s", put, g_mount, g_pathfilter);
            if (skip) printf(", %d skipped (a file with that name already exists)", skip);
            if (err) printf(", %d failed", err);
            printf("\n");
        }
    }
    return 0;
}
