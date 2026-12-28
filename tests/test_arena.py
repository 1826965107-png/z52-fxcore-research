"""Host C & AArch64 Pure-RO tests for bounded local Arena primitive (runtime/services/z52_arena.h)."""
from __future__ import annotations

import shutil
import tempfile
import unittest
from pathlib import Path

from tests.helpers import assert_aarch64_pure_ro, compile_and_run_host_c, prepare_target_gen_dir
from z52patch.builder import RUNTIME_INCLUDE_DIRS

ROOT = Path(__file__).resolve().parents[1]
FW_DIR = ROOT / "firmware" / "z52_c120"


class TestLocalArenaPrimitive(unittest.TestCase):
    @unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "host C compiler required")
    def test_arena_bounds_alignment_overflow_rewind_and_isolation(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "z52_arena.h"

int main(void) {
    uint8_t buf_a[512] __attribute__((aligned(64)));
    uint8_t buf_b[128] __attribute__((aligned(64)));
    memset(buf_a, 0xA5, sizeof(buf_a));
    memset(buf_b, 0x5A, sizeof(buf_b));

    z52_arena_t a, b;

    /* 1. Invalid init arguments rejected cleanly */
    assert(z52_arena_init(NULL, buf_a, sizeof(buf_a)) == Z52_ARENA_ERR_ARG);
    assert(z52_arena_init(&a, NULL, sizeof(buf_a)) == Z52_ARENA_ERR_ARG);
    assert(z52_arena_init(&a, buf_a, 0u) == Z52_ARENA_ERR_ARG);
    assert(!z52_arena_is_valid(&a));
    assert(z52_arena_alloc(&a, 16u, 8u) == NULL);

    /* 2. Normal init + exact capacity & alignment matrix */
    assert(z52_arena_init(&a, buf_a, sizeof(buf_a)) == Z52_ARENA_OK);
    assert(z52_arena_init(&b, buf_b, sizeof(buf_b)) == Z52_ARENA_OK);
    assert(z52_arena_used(&a) == 0u && z52_arena_remaining(&a) == 512u);

    uint8_t *p1 = (uint8_t *)z52_arena_alloc(&a, 3u, 1u);
    assert(p1 == buf_a);
    p1[0] = 0x11u; p1[1] = 0x22u; p1[2] = 0x33u;

    uint8_t *p2 = (uint8_t *)z52_arena_alloc_zero(&a, 24u, 16u);
    assert(p2 != NULL && (((uintptr_t)p2 & 15u) == 0u));
    for (uint32_t i = 0u; i < 24u; i++) assert(p2[i] == 0u);
    assert(z52_arena_used(&a) == 16u + 24u);

    uint8_t *p3 = (uint8_t *)z52_arena_alloc(&a, 64u, 64u);
    assert(p3 != NULL && (((uintptr_t)p3 & 63u) == 0u));
    assert(z52_arena_used(&a) == 128u);
    assert(z52_arena_contains_live(&a, p1, 3u) == 1);
    assert(z52_arena_contains_live(&a, p3, 64u) == 1);
    assert(z52_arena_contains_live(&a, p3, 65u) == 0);
    assert(z52_arena_contains_live(&a, buf_b, 8u) == 0);

    /* 3. Overflow, zero size, non-power-of-two align, and OOM must NOT move cursor or corrupt data */
    uint32_t used_before = z52_arena_used(&a);
    uint32_t fails_before = z52_arena_fail_count(&a);
    assert(z52_arena_alloc(&a, 0u, 8u) == NULL);
    assert(z52_arena_alloc(&a, 16u, 0u) == NULL);
    assert(z52_arena_alloc(&a, 16u, 12u) == NULL);
    assert(z52_arena_alloc(&a, 0xFFFFFFFFu, 8u) == NULL);
    assert(z52_arena_alloc(&a, 16u, 0x80000000u) == NULL);
    assert(z52_arena_alloc(&a, 512u - used_before + 1u, 1u) == NULL);
    assert(z52_arena_used(&a) == used_before);
    assert(z52_arena_fail_count(&a) == fails_before + 6u);
    assert(p1[0] == 0x11u && p1[1] == 0x22u && p1[2] == 0x33u);

    /* Exact remaining fill succeeds */
    void *p_exact = z52_arena_alloc(&a, 512u - used_before, 1u);
    assert(p_exact != NULL && z52_arena_remaining(&a) == 0u && z52_arena_peak(&a) == 512u);
    assert(z52_arena_alloc(&a, 1u, 1u) == NULL);

    /* 4. Unaligned backing buffer still produces aligned pointers without overflow */
    z52_arena_t unaligned;
    assert(z52_arena_init(&unaligned, buf_b + 3u, 64u) == Z52_ARENA_OK);
    void *pu = z52_arena_alloc(&unaligned, 16u, 32u);
    assert(pu != NULL && (((uintptr_t)pu & 31u) == 0u));
    assert(z52_arena_contains_live(&unaligned, pu, 16u) == 1);

    /* 5. Nested marks, rewind, duplicate-rewind rejection, cross-pool rejection, and stale post-reset mark */
    assert(z52_arena_reset(&a) == Z52_ARENA_OK);
    assert(z52_arena_used(&a) == 0u && z52_arena_peak(&a) == 512u);

    z52_arena_mark_t m0, m1, m_b;
    assert(z52_arena_mark(&a, &m0) == Z52_ARENA_OK);
    assert(z52_arena_alloc(&a, 64u, 64u) != NULL);
    assert(z52_arena_mark(&a, &m1) == Z52_ARENA_OK);
    void *inner = z52_arena_alloc(&a, 128u, 64u);
    assert(inner != NULL && z52_arena_used(&a) == 192u);

    /* Cross-pool mark misuse rejected */
    assert(z52_arena_mark(&b, &m_b) == Z52_ARENA_OK);
    assert(z52_arena_rewind(&a, &m_b) == Z52_ARENA_ERR_OWNER);
    assert(z52_arena_used(&a) == 192u);

    /* Inner rewind succeeds; duplicate rewind of consumed mark rejected */
    assert(z52_arena_rewind(&a, &m1) == Z52_ARENA_OK);
    assert(z52_arena_used(&a) == 64u);
    assert(z52_arena_contains_live(&a, inner, 128u) == 0);
    assert(z52_arena_rewind(&a, &m1) == Z52_ARENA_ERR_STALE);

    /* Outer rewind after nested re-allocation invalidates deeper mark (ABA truncation regression) */
    z52_arena_mark_t m2;
    assert(z52_arena_alloc(&a, 32u, 16u) != NULL);
    assert(z52_arena_mark(&a, &m2) == Z52_ARENA_OK); /* m2.offset == 96, depth == 1 */
    assert(z52_arena_alloc(&a, 32u, 16u) != NULL);
    assert(z52_arena_rewind(&a, &m0) == Z52_ARENA_OK);
    assert(z52_arena_used(&a) == 0u);
    uint8_t *live_after_outer = (uint8_t *)z52_arena_alloc(&a, 160u, 16u);
    assert(live_after_outer != NULL && z52_arena_used(&a) == 160u);
    memset(live_after_outer, 0xCC, 160u);
    /* Even though used (160) >= m2.offset (96), stale inner m2 MUST fail and leave 160 B untouched */
    assert(z52_arena_rewind(&a, &m2) == Z52_ARENA_ERR_STALE);
    assert(z52_arena_used(&a) == 160u);
    for (uint32_t i = 0u; i < 160u; i++) assert(live_after_outer[i] == 0xCCu);
    /* Pushing new scopes up to depth 1 still rejects stale m2 due to monotonic 64-bit scope_id */
    z52_arena_mark_t n0, n1;
    assert(z52_arena_mark(&a, &n0) == Z52_ARENA_OK);
    assert(z52_arena_mark(&a, &n1) == Z52_ARENA_OK);
    assert(z52_arena_rewind(&a, &m2) == Z52_ARENA_ERR_STALE);
    assert(z52_arena_rewind(&a, &n0) == Z52_ARENA_OK);

    /* Bounded scope depth (Z52_ARENA_MAX_SCOPES == 16) enforced cleanly */
    assert(z52_arena_reset(&a) == Z52_ARENA_OK);
    z52_arena_mark_t stack_marks[Z52_ARENA_MAX_SCOPES + 1u];
    for (uint32_t d = 0u; d < Z52_ARENA_MAX_SCOPES; d++) {
        assert(z52_arena_mark(&a, &stack_marks[d]) == Z52_ARENA_OK);
    }
    assert(z52_arena_mark(&a, &stack_marks[Z52_ARENA_MAX_SCOPES]) == Z52_ARENA_ERR_DEPTH);
    assert(z52_arena_rewind(&a, &stack_marks[0]) == Z52_ARENA_OK);

    /* Reset invalidates live mark (even at offset 0!) and reset_zero clears backing memory */
    z52_arena_mark_t m_pre_reset;
    assert(z52_arena_mark(&a, &m_pre_reset) == Z52_ARENA_OK);
    uint8_t *dirty = (uint8_t *)z52_arena_alloc(&a, 32u, 8u);
    assert(dirty != NULL);
    memset(dirty, 0xEE, 32u);
    assert(z52_arena_reset_zero(&a) == Z52_ARENA_OK);
    for (uint32_t i = 0u; i < 32u; i++) assert(buf_a[i] == 0u);
    assert(z52_arena_rewind(&a, &m_pre_reset) == Z52_ARENA_ERR_STALE);

    /* Uninitialized / zeroed mark rejected */
    z52_arena_mark_t zmark;
    memset(&zmark, 0, sizeof(zmark));
    assert(z52_arena_rewind(&a, &zmark) == Z52_ARENA_ERR_STALE);

    printf("ARENA_HOST_C_ALL_OK\n");
    return 0;
}
"""
        run = compile_and_run_host_c(
            self,
            harness,
            extra_flags=("-Wall", "-Wextra", "-Werror"),
            compiler=cc,
            exe_name="test_z52_arena",
        )
        self.assertIn("ARENA_HOST_C_ALL_OK", run.stdout)

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_arena_aarch64_pure_ro(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = prepare_target_gen_dir(Path(td))
            probe_c = td_p / "arena_probe.c"
            probe_c.write_text(
                '#include "z52_arena.h"\n'
                "void *z52_arena_probe_use(z52_arena_t *a, void *buf, uint32_t cap) {\n"
                "    z52_arena_mark_t m;\n"
                "    if (z52_arena_init(a, buf, cap) != Z52_ARENA_OK) return NULL;\n"
                "    if (z52_arena_mark(a, &m) != Z52_ARENA_OK) return NULL;\n"
                "    void *p = z52_arena_alloc_zero(a, 64u, 16u);\n"
                "    if (!p) { (void)z52_arena_rewind(a, &m); return NULL; }\n"
                "    return p;\n"
                "}\n",
                encoding="utf-8",
            )
            assert_aarch64_pure_ro(
                self,
                [probe_c],
                include_dirs=[td_p, FW_DIR, *RUNTIME_INCLUDE_DIRS],
            )


if __name__ == "__main__":
    unittest.main()
