"""Validate both stock C1.20 monitor tables, including the LCD lookalike."""
import struct
import unittest
from pathlib import Path

from features import PRESETS, resolve_features
from features.display.desqueeze.feature import HERE, RATIOS
from tests.helpers import compile_and_run_host_c
from z52patch.image import Image, ROOT, MAIN_BYTES


class TestDesqueeze(unittest.TestCase):
    def test_opt_in(self):
        self.assertNotIn("desqueeze", PRESETS["full"])
        features = resolve_features([*PRESETS["full"], "desqueeze"])
        dsq = next(f for f in features if f.name == "desqueeze")
        self.assertEqual(len(dsq.hooks()), 10)
        self.assertEqual(dsq.settings()[0].storage, "session")
        self.assertEqual(len(dsq.menu_items()[0].widget.options), len(RATIOS) + 1)
        self.assertTrue(dsq.uses_mp_disp)

    def test_fit(self):
        compile_and_run_host_c(self, r"""
#include <assert.h>
#include <string.h>
#include "geometry.h"
int main(void) {
    static const unsigned factors[] = {100,125,130,133,150,160,180,200};
    for (unsigned dev=0; dev<3; ++dev) {
        for (unsigned a=0; a<2; ++a) {
            unsigned x = dev==2 ? 128 : 0;
            unsigned w = dev==1 ? 1280 : 1024;
            unsigned h = dev==1 ? (a ? 720 : 852) : (a ? 576 : 682);
            unsigned y = dev ? ((960-h)/2 & ~1u) : (a ? 54 : 0);
            uint16_t ref[4] = {x,y,x+w,y+h}, r[4];
            for (unsigned idx=0; idx<DSQ_COUNT; ++idx) {
                memcpy(r,ref,sizeof r);
                assert(dsq_fit(dev,a,idx,r) == (idx!=0));
                unsigned hh=r[3]-r[1], k=factors[idx];
                assert(r[0]==x && r[2]==x+w && r[1]>=y && r[3]<=y+h);
                assert((r[3]|r[1])%2==0 && hh>0);
                assert(hh*k <= 100*h+k && hh*k+k >= 100*h);
                assert(r[1]+r[3]+2u >= 2*y+h && r[1]+r[3]+0u <= 2*y+h+2);
                uint16_t saved[4];
                memcpy(saved,r,sizeof r);
                if (idx) assert(!dsq_fit(dev,a,idx,r));
                assert(!memcmp(saved,r,sizeof r));
            }
            memcpy(r,ref,sizeof r);
            for (unsigned d=3; d<12; ++d) assert(!dsq_fit(d,a,7,r));
            assert(!dsq_fit(dev,4,7,r) && !dsq_fit(dev,a,99,r));
            assert(!memcmp(ref,r,sizeof r));
            r[1]++;
            assert(!dsq_fit(dev,a,3,r) && r[1]==y+1);
        }
    }
    return 0;
}
""", include_dirs=[HERE])

    def test_c120_rom(self):
        path = ROOT / "local/unpacked_z52/eg2270_0120i0.bi"
        if not path.is_file():
            self.skipTest("C1.20 stock image not present")
        data = path.read_bytes()
        self.assertIn(len(data), (MAIN_BYTES, MAIN_BYTES + 2))
        im = Image(data[:MAIN_BYTES])
        expected = [(0,0,1024,682,0,54,1024,630),
                    (0,54,1280,906,0,120,1280,840),
                    (128,138,1152,820,128,192,1152,768)]
        for base in (0x448971B8, 0x44897398):
            for dev in (0,1,2,9):
                self.assertEqual(struct.unpack("<8H", im.read(base+40*dev,16)),
                                 expected[0 if dev==9 else dev])
