#!/usr/bin/env python3
r"""
Package the Extra High (8x) texture pack and built .geode mod for a GitHub Release.

Outputs into D:\Filer\Programming\GDxHigh\dist\:
  - Vanilla-Extra-High-8x.zip         (flat zip root: pack.json, pack.png, *-xuhd.*, icons/*)
  - Vanilla-Extra-High-8x.zip.sha256  (SHA-256 hex consumed by the in-mod auto-downloader)
  - snix.extra_high_quality.geode     (copied from build/ if present)

Usage:
  python tools/package_release_pack.py
  python tools/package_release_pack.py --optimize   # lossless oxipng pass on a temp copy first
"""

from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import shutil
import subprocess
import tempfile
import time
import zipfile


PROJECT_DIR = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_PACK_DIR = pathlib.Path(
    r"C:\Program Files (x86)\Steam\steamapps\common\Geometry Dash"
    r"\geode\config\geode.texture-loader\packs\Vanilla Extra High (8x)"
)
DEFAULT_OUT_DIR = PROJECT_DIR / "dist"
DEFAULT_GEODE_FILE = PROJECT_DIR / "build" / "snix.extra_high_quality.geode"
ZIP_NAME = "Vanilla-Extra-High-8x.zip"
SHA_NAME = "Vanilla-Extra-High-8x.zip.sha256"


def is_pack_file(rel: pathlib.Path) -> bool:
    low = rel.name.lower()
    if low.endswith(".tmp.png") or low.startswith("."):
        return False
    return low in ("pack.json", "pack.png") or "-xuhd." in low


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def maybe_optimize_pngs(pack_copy: pathlib.Path) -> None:
    oxipng = shutil.which("oxipng")
    if not oxipng:
        print("[package] oxipng not found on PATH; skipping lossless PNG optimization.")
        return
    pngs = sorted(p for p in pack_copy.rglob("*.png") if p.is_file())
    print(f"[package] Running lossless oxipng -o 3 on {len(pngs)} PNGs...", flush=True)
    t0 = time.perf_counter()
    # Chunk arguments to stay well under Windows' 32 KB command-line limit
    batch: list[str] = []
    char_len = 0
    for p in pngs:
        s = str(p)
        if batch and char_len + len(s) + 1 > 20000:
            subprocess.run([oxipng, "-o", "3", "--quiet", *batch], check=True)
            batch.clear()
            char_len = 0
        batch.append(s)
        char_len += len(s) + 1
    if batch:
        subprocess.run([oxipng, "-o", "3", "--quiet", *batch], check=True)
    print(f"[package] oxipng completed in {time.perf_counter() - t0:.1f}s.", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser(description="Package Vanilla Extra High (8x) for GitHub Releases.")
    parser.add_argument("--pack-dir", type=pathlib.Path, default=DEFAULT_PACK_DIR)
    parser.add_argument("--out-dir", type=pathlib.Path, default=DEFAULT_OUT_DIR)
    parser.add_argument("--geode", type=pathlib.Path, default=DEFAULT_GEODE_FILE)
    parser.add_argument(
        "--optimize",
        action="store_true",
        help="Run lossless oxipng on a temporary copy of the pack before zipping (requires oxipng on PATH).",
    )
    args = parser.parse_args()

    if not args.pack_dir.is_dir():
        raise FileNotFoundError(f"Pack directory not found: {args.pack_dir}")

    t0 = time.perf_counter()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    zip_path = args.out_dir / ZIP_NAME
    sha_path = args.out_dir / SHA_NAME

    temp_root: pathlib.Path | None = None
    source_root = args.pack_dir
    try:
        if args.optimize:
            temp_root = pathlib.Path(tempfile.mkdtemp(prefix="gdxh_pkg_"))
            source_root = temp_root / "pack"
            print(f"[package] Copying pack to temp directory for optimization...", flush=True)
            shutil.copytree(args.pack_dir, source_root)
            maybe_optimize_pngs(source_root)

        files = sorted(
            p for p in source_root.rglob("*")
            if p.is_file() and is_pack_file(p.relative_to(source_root))
        )
        if not files:
            raise RuntimeError(f"No -xuhd pack files found in {source_root}")

        tmp_zip = zip_path.with_suffix(".zip.tmp")
        print(f"[package] Writing {len(files)} files to {zip_path} ...", flush=True)
        # PNGs are already compressed; store PNGs uncompressed for faster download extraction,
        # and deflate XML/FNT/JSON text descriptors.
        with zipfile.ZipFile(tmp_zip, "w", allowZip64=True) as zf:
            for p in files:
                rel = p.relative_to(source_root).as_posix()
                comp = zipfile.ZIP_STORED if p.suffix.lower() == ".png" else zipfile.ZIP_DEFLATED
                zf.write(p, arcname=rel, compress_type=comp)
        os.replace(tmp_zip, zip_path)

        digest = sha256_file(zip_path)
        sha_path.write_text(f"{digest}  {ZIP_NAME}\n", encoding="utf-8", newline="\n")

        if args.geode.is_file():
            dst_geode = args.out_dir / args.geode.name
            shutil.copy2(args.geode, dst_geode)
            print(f"[package] Copied mod: {dst_geode} ({dst_geode.stat().st_size / 1024:.1f} KB)")

        size_mb = zip_path.stat().st_size / (1024 * 1024)
        print(f"[package] Done in {time.perf_counter() - t0:.1f}s:")
        print(f"  Archive: {zip_path} ({size_mb:.1f} MB, {len(files)} files)")
        print(f"  SHA-256: {digest} -> {sha_path}")
        print(f"  Publish with:")
        print(f'    gh release create v1.0.0 "{zip_path}" "{sha_path}" "{args.out_dir / args.geode.name}" --title "v1.0.0"')
    finally:
        if temp_root is not None:
            shutil.rmtree(temp_root, ignore_errors=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
