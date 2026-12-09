/*
 * test_mc_accept.c — 任务八条硬性要求中前四条 + 第 8 条的端到端验收。
 *
 * 场景：N=512 块（每块 16 字节载荷），按节拍制造约 40% 空闲、
 * 约 80 个碎片洞（最大洞仅 4 块）。申请 5 块时总量足够却失败；
 * 整理后空闲合成一段连续空间、占用块载荷逐字节不变、空闲总量相等，
 * 同一申请成功。另验证 auto-compact 策略与 mca_verify 不变量自检。
 *
 * 退出码 0 = 全部断言通过；非 0 = 有条款不成立。
 */
#include <stdio.h>
#include "mc_arena.h"
#include "mc_test_util.h"

static int g_failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  [PASS] %s\n", msg); } \
    else { printf("  [FAIL] %s (%s:%d)\n", msg, __FILE__, __LINE__); g_failures++; } \
} while (0)

int main(void) {
    const uint32_t N = 512, BB = 16;
    printf("== test_mc_accept: N=%u block_bytes=%u ==\n", N, BB);

    mca_arena_t *a = mca_arena_new(N, BB);
    CHECK(a != NULL, "arena created");

    mc_frag_plan_t p = mc_build_fragmented(a, N, BB, 20261209);
    mca_stats_t st;
    CHECK(mca_stats(a, &st) == 0, "stats readable");
    printf("  layout: free=%u (%.1f%%) holes=%u largest=%u request=%u frag=%.4f\n",
           p.free_blocks, 100.0 * (double)p.free_blocks / N,
           p.hole_count, p.largest_hole, p.request, st.fragmentation_rate);

    CHECK(p.hole_count >= 30, "fragment count is dozens (几十处)");
    CHECK((double)p.free_blocks / N > 0.30 && (double)p.free_blocks / N < 0.55,
          "free ratio is about 40% (总量还有四成空着)");
    CHECK(p.request > p.largest_hole, "request bigger than every hole");
    CHECK(p.request <= p.free_blocks, "total free is sufficient for request");
    CHECK(st.largest_free_run == p.largest_hole, "stats largest run matches plan");
    CHECK(st.fragmentation_rate > 0.9, "fragmentation rate high before compaction");

    /* —— 现象复现：总量够，大块申请失败（碎片未整理） —— */
    uint64_t before = mca_alloc(a, p.request);
    printf("  pre-compact alloc(%u) -> id=%llu (expect 0 = failure)\n",
           p.request, (unsigned long long)before);
    CHECK(before == 0, "criterion setup: alloc fails while total free suffices");
    CHECK(mca_verify(a, NULL, 0) == 0, "invariants hold before compaction");

    /* —— 执行整理 —— */
    mca_compact_report_t rep;
    CHECK(mca_compact(a, &rep) == 0, "mca_compact completes");
    printf("  compact: free %u->%u | largest %u->%u | holes %u->%u | "
           "moved_blocks=%llu relocated=%u bytes=%llu ns=%llu | frag %.4f->%.4f | ok=%d\n",
           rep.free_before, rep.free_after,
           rep.largest_before, rep.largest_after,
           rep.holes_before, rep.holes_after,
           (unsigned long long)rep.moved_blocks, rep.handles_relocated,
           (unsigned long long)rep.bytes_moved, (unsigned long long)rep.duration_ns,
           rep.frag_before, rep.frag_after, rep.ok);

    CHECK(rep.free_unchanged, "criterion 4/8: free total identical before/after");
    CHECK(rep.free_after == p.free_blocks, "free_after equals layout free count");
    CHECK(rep.contiguous_after, "criterion 2: free space becomes one contiguous run");
    CHECK(rep.holes_after == 1, "exactly one free extent after compaction");
    CHECK(rep.largest_after == rep.free_after, "largest run == total free after");
    CHECK(rep.occupied_preserved, "criterion 3: occupied block set/count preserved");
    CHECK(rep.checksum_ok, "criterion 3: all payload checksums match after move");
    CHECK(rep.ok, "compact report ok flag");

    /* 独立于整理内部校验，逐字节复核图案。 */
    int bad = mc_check_patterns(a, N, BB);
    CHECK(bad == 0, "every surviving payload byte pattern intact (occupied blocks unchanged)");
    CHECK(mca_verify(a, NULL, 0) == 0, "mca_verify passes after compaction");

    /* —— 条款 1：整理之后同样的申请成功 —— */
    uint64_t id = mca_alloc(a, p.request);
    printf("  post-compact alloc(%u) -> id=%llu\n", p.request, (unsigned long long)id);
    CHECK(id != 0, "criterion 1: the same request succeeds after compaction");
    uint32_t off = 0, len = 0;
    CHECK(mca_handle_info(a, id, &off, &len, NULL) == 0 && len == p.request,
          "new handle has requested length");
    CHECK(off == N - p.free_blocks, "new allocation starts at packed free boundary");
    CHECK(mca_verify(a, NULL, 0) == 0, "mca_verify passes after the successful alloc");
    mca_arena_delete(a);

    /* —— 托管策略：auto-compact 让碎片布局下的申请直接成功 —— */
    mca_arena_t *b = mca_arena_new(N, BB);
    mc_frag_plan_t p2 = mc_build_fragmented(b, N, BB, 777);
    mca_arena_set_auto_compact(b, 1);
    uint64_t id2 = mca_alloc(b, p2.request);
    mca_stats_t st2;
    mca_stats(b, &st2);
    printf("  auto-compact alloc(%u) -> id=%llu compactions=%llu frag_after=%.4f\n",
           p2.request, (unsigned long long)id2,
           (unsigned long long)st2.compaction_count, st2.fragmentation_rate);
    CHECK(id2 != 0, "auto-compact policy: fragmented request succeeds on first attempt");
    CHECK(st2.compaction_count >= 1, "auto compaction actually ran");
    CHECK(mca_verify(b, NULL, 0) == 0, "mca_verify passes under auto-compact");
    mca_arena_delete(b);

    if (g_failures) {
        printf("test_mc_accept: FAIL (%d failed checks)\n", g_failures);
        return 1;
    }
    printf("test_mc_accept: PASS — criteria 1,2,3,4,8 all hold\n");
    return 0;
}
