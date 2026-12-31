"""Validate control/single/full dynamic patches against the rebuilt v2.0 manifest."""
import hashlib
import json
from pathlib import Path

from z52patch.manifest import verify_loader_manifest, verify_wl_patch_against_manifest
from z52patch.wl_patch import unpack_wl_patch


def main():
    loader = verify_loader_manifest(Path("build/loader/loader_manifest.json"),
                                    expected_profile="release")
    for name in ("control", "single", "minimal", "full", "merged-full"):
        root = Path("build", name)
        if name == "minimal" and not (root / "patch_manifest.json").is_file():
            continue
        manifest = json.loads((root / "patch_manifest.json").read_text())
        raw = (root / "Z52/WL.PATCH").read_bytes()
        hdr = verify_wl_patch_against_manifest(raw, loader)
        info, code, data = unpack_wl_patch(raw)
        assert info == hdr and len(code) == hdr.code_size and not data and not hdr.bss_size
        digest = hashlib.sha256(raw).hexdigest()
        assert digest == manifest["wl_patch_sha256"]
        print(name, "bytes", len(raw), "code", hdr.code_size, "crc", hex(hdr.crc32), digest)
        if name == "control":
            assert digest == "101c12acac85fb12101b7a44709590d00ee56c05382142752de4979b71ad25e5"
    print("pairing OK")


if __name__ == "__main__":
    main()
