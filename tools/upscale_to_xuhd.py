#!/usr/bin/env python3
"""
Geometry Dash Extra High Quality (8x, -xuhd) Texture Pack Generator.
Powered by the Texture-Manager-2 (release/0.5.1) split AI upscaler + post-processing pipeline.

Pipeline per texture category:
  - Icons (`icons/*.plist`, non-glow frames):
      Per-sprite split (de-rotated upright) -> TM2 bleed_transparent_rgb + pad_replicate(12, align8)
      -> realesrgan-ncnn-vulkan (realesr-animevideov3 4x -> Triangle/bilinear downscale to 2x)
      -> TM2 image_finish (clear_orthogonally_isolated_pixels -> bimodal sharpen 0.4
         -> corner-locked Laplacian ink/occupancy contour smoothing + 4x4 supersampled 1px AA)
      -> exact in-place 2x spritesheet re-packing.
  - Icon glow frames (`*_glow_001.png`):
      TM2 bleed_transparent_rgb + smooth Lanczos 2x (preserves soft radial falloff & exact alignment).
  - Menus, UI & GameSheets (`GJ_GameSheet*`, `GJ_LaunchSheet`, `GJ_ShopSheet*`, `PlayerExplosion_*`,
    standalone UI PNGs):
      Per-sprite split (for sheets) -> TM2 bleed_transparent_rgb + pad_replicate(12, align8)
      -> waifu2x-ncnn-vulkan (models-cunet 2x, -n -1, -t 200) with alpha-sanity retry guard
      -> TM2 image_finish (clear_orthogonally_isolated_pixels -> bimodal hard-edge sharpen 1.0)
      -> exact in-place 2x spritesheet re-packing.
  - Bitmap Fonts (`*Font*.png` + `.fnt`):
      Glyph-rect-clamped RGB bleed -> waifu2x-ncnn-vulkan (models-cunet 2x, -t 200)
      -> TM2 bimodal hard-edge sharpen 1.0 + exact 2x `-xuhd.fnt`.
  - Seamless tiled backgrounds & grounds (`game_bg_*`, `groundSquare_*`, `fg_*`):
      Horizontal wrap-pad + vertical edge-pad -> waifu2x-ncnn-vulkan (models-cunet 2x, -t 200)
      -> TM2 bimodal hard-edge sharpen 1.0 (100% seamless horizontal tiling).
  - Soft glow / additive fire (`GJ_GameSheetGlow`, `FireSheet_*`, `streak*`, etc.):
      Frame-clamped RGB bleed + smooth Lanczos 2x.
  - Pixel art (`PixelSheet_01`, `pixel`):
      Exact 2x nearest-neighbor scaling.

Atlas gutters:
  Many vanilla sheets repeat a frame's edge pixels in the 1 px gutter around it, so linear filtering
  and mipmaps never blend a solid edge with transparent space. Re-packed sheets do the same with a
  2 px border, for exactly the frames where the `-uhd` sheet does it (see `extrude_frame_gutters`).
  `--patch-gutters` applies only that step to an existing pack, without running the AI again.
"""

from __future__ import annotations

import argparse
from concurrent.futures import Future, ThreadPoolExecutor
import ctypes
import json
import os
import pathlib
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from typing import Any

import numpy as np
from PIL import Image


TOOLS_DIR = pathlib.Path(__file__).resolve().parent
BIN_DIR = TOOLS_DIR / "bin"
REALESRGAN_EXE = BIN_DIR / "realesrgan" / "realesrgan-ncnn-vulkan.exe"
REALESRGAN_MODELS = BIN_DIR / "realesrgan" / "models"
WAIFU2X_EXE = BIN_DIR / "waifu2x" / "waifu2x-ncnn-vulkan.exe"
WAIFU2X_MODELS = BIN_DIR / "waifu2x" / "models-cunet"
TM2_FINISH_DLL = BIN_DIR / "tm2_finish.dll"

DEFAULT_GD_RESOURCES = pathlib.Path(
    r"C:\Program Files (x86)\Steam\steamapps\common\Geometry Dash\Resources"
)
DEFAULT_OUTPUT_PACK = pathlib.Path(
    r"C:\Program Files (x86)\Steam\steamapps\common\Geometry Dash\geode\config\geode.texture-loader\packs\Vanilla Extra High (8x)"
)

UPSCALE_EDGE_PAD = 12
# 1 px `-uhd` gutter extrusion == 2 px in the 2x sheet; keeps mip level 1 free of edge bleeding.
GUTTER_EXTRUDE_PX = 2

SKIP_TOP_DIRS = {"absolllute.megahack", "levels", "mapimages", "random_sounds", "sfx", "songs"}
SKIP_BASE_PREFIXES = ("fps_images", "player_46+47(glow)")
# GJ_GameSheetIcons only exists in -hd/plain for Medium/Low quality; High/Extra High loads icons/*.plist.
SKIP_EXACT_BASES = {"gj_gamesheeticons"}

PIXEL_ART_BASES = {
    "pixelsheet_01",
    "pixel",
}

SOFT_GLOW_PREFIXES = (
    "gj_gamesheetglow",
    "firesheet_",
    "fireboost_",
    "shipfire",
    "streak",
    "gj_gradientbg",
    "gravityline_",
    "loadingcircle",
    "smalldot",
)
SOFT_GLOW_EXACT = {
    "circle",
    "sun",
    "square",
}

TILED_WRAP_PREFIXES = (
    "game_bg_",
    "groundsquare_",
    "fg_",
)


# ---------------------------------------------------------------------------
# Native TM2 0.5.1 C++ finish helper (`bin/tm2_finish.dll`)
# ---------------------------------------------------------------------------
class Tm2FinishLib:
    def __init__(self, dll_path: pathlib.Path = TM2_FINISH_DLL):
        if not dll_path.is_file():
            raise FileNotFoundError(
                f"Missing native TM2 finish DLL at {dll_path}. "
                f"Build tools/tm2_finish.cpp into tools/bin/tm2_finish.dll first."
            )
        self._dll = ctypes.CDLL(str(dll_path))
        self._dll.tm2_bleed_transparent_rgb.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int
        ]
        self._dll.tm2_bleed_transparent_rgb.restype = None
        self._dll.tm2_finish_sprite.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int
        ]
        self._dll.tm2_finish_sprite.restype = None

    def bleed_rgba(self, rgba: np.ndarray, max_passes: int = 20) -> np.ndarray:
        arr = np.ascontiguousarray(rgba, dtype=np.uint8).copy()
        h, w, _ = arr.shape
        if w > 0 and h > 0:
            self._dll.tm2_bleed_transparent_rgb(arr.ctypes.data, int(w), int(h), int(max_passes))
        return arr

    def finish_sprite(self, rgba: np.ndarray, is_icon: bool, is_extra: bool = False) -> np.ndarray:
        arr = np.ascontiguousarray(rgba, dtype=np.uint8).copy()
        h, w, _ = arr.shape
        if w > 0 and h > 0:
            self._dll.tm2_finish_sprite(
                arr.ctypes.data,
                int(w),
                int(h),
                1 if is_icon else 0,
                1 if is_extra else 0,
            )
        return arr


# ---------------------------------------------------------------------------
# NVIDIA Vulkan ICD discovery (matches TM2 upscaler_sidecar.rs)
# ---------------------------------------------------------------------------
def find_nvidia_vulkan_icd() -> str | None:
    repo = pathlib.Path(r"C:\Windows\System32\DriverStore\FileRepository")
    if repo.is_dir():
        try:
            for entry in repo.iterdir():
                if entry.is_dir() and entry.name.lower().startswith("nv"):
                    cand = entry / "nv-vk64.json"
                    if cand.is_file():
                        return str(cand)
        except OSError:
            pass
    fallback = pathlib.Path(r"C:\Windows\System32\nv-vk64.json")
    return str(fallback) if fallback.is_file() else None


def make_vulkan_env(nvidia_icd: str | None) -> dict[str, str]:
    env = os.environ.copy()
    env["VK_LOADER_LAYERS_DISABLE"] = "~implicit~*"
    if nvidia_icd:
        env["VK_ICD_FILENAMES"] = nvidia_icd
        env["VK_DRIVER_FILES"] = nvidia_icd
    return env


# ---------------------------------------------------------------------------
# Padding & Preparation Helpers (TM2 0.5.1 exact semantics)
# ---------------------------------------------------------------------------
def pad_replicate_align8(arr: np.ndarray, pad: int = UPSCALE_EDGE_PAD, wrap_x: bool = False) -> np.ndarray:
    h, w, _ = arr.shape
    out_w = w + pad * 2
    out_h = h + pad * 2
    if out_w % 8 != 0:
        out_w += 8 - (out_w % 8)
    if out_h % 8 != 0:
        out_h += 8 - (out_h % 8)
    pad_right = out_w - w - pad
    pad_bottom = out_h - h - pad
    if wrap_x:
        # Seamless horizontal tiling for GD backgrounds/grounds/foregrounds; clamp vertically.
        x_padded = np.pad(arr, ((0, 0), (pad, pad_right), (0, 0)), mode="wrap")
        return np.pad(x_padded, ((pad, pad_bottom), (0, 0), (0, 0)), mode="edge")
    return np.pad(arr, ((pad, pad_bottom), (pad, pad_right), (0, 0)), mode="edge")


def bleed_clamped_rects(
    tm2: Tm2FinishLib,
    rgba: np.ndarray,
    rects: list[tuple[int, int, int, int]],
    passes: int = 4,
) -> np.ndarray:
    h, w, _ = rgba.shape
    out = np.ascontiguousarray(rgba, dtype=np.uint8).copy()
    for rx, ry, rw, rh in rects:
        x0 = max(0, rx)
        y0 = max(0, ry)
        x1 = min(w, rx + rw)
        y1 = min(h, ry + rh)
        if x1 <= x0 or y1 <= y0:
            continue
        sub = out[y0:y1, x0:x1, :]
        a = sub[:, :, 3]
        if int(a.min()) > 8 or int(a.max()) <= 8:
            continue
        out[y0:y1, x0:x1, :] = tm2.bleed_rgba(sub, max_passes=passes)
    # 1px outer gutter bleed for clean mipmap borders
    return tm2.bleed_rgba(out, max_passes=1)


# ---------------------------------------------------------------------------
# TM2 0.5.1 ncnn-Vulkan Sidecar Runner with Adaptive Bisection & Alpha Guard
# ---------------------------------------------------------------------------
@dataclass
class PreparedSprite:
    key: Any
    orig_w: int
    orig_h: int
    has_opaque: bool
    fully_opaque: bool
    prepared: np.ndarray   # padded RGBA ready for sidecar
    wrap_x: bool = False


class Tm2SidecarRunner:
    def __init__(
        self,
        tm2: Tm2FinishLib,
        work_root: pathlib.Path,
        cpu_pool: ThreadPoolExecutor,
        waifu2x_tile: int = 200,
        realesrgan_tile: int = 128,
    ):
        self.tm2 = tm2
        self.work_root = work_root
        self.work_root.mkdir(parents=True, exist_ok=True)
        self.cpu_pool = cpu_pool
        self.waifu2x_tile = waifu2x_tile
        self.realesrgan_tile = realesrgan_tile
        self.nvidia_icd = find_nvidia_vulkan_icd()
        self.env = make_vulkan_env(self.nvidia_icd)
        self._batch_seq = 0
        self.alpha_retries = 0
        self.bisect_retries = 0

        if not REALESRGAN_EXE.is_file() or not REALESRGAN_MODELS.is_dir():
            raise FileNotFoundError(f"Missing Real-ESRGAN sidecar under {BIN_DIR / 'realesrgan'}")
        if not WAIFU2X_EXE.is_file() or not WAIFU2X_MODELS.is_dir():
            raise FileNotFoundError(f"Missing Waifu2x sidecar under {BIN_DIR / 'waifu2x'}")

    def _run_cli(
        self,
        engine: str,
        in_path: pathlib.Path,
        out_path: pathlib.Path,
        tile: int | None = None,
        gpu_id: int = 0,
        threads: str | None = None,
    ) -> None:
        if engine == "realesrgan":
            t = self.realesrgan_tile if tile is None else tile
            j = ("1:1:1" if gpu_id < 0 else "1:2:2") if threads is None else threads
            cmd = [
                str(REALESRGAN_EXE),
                "-i", str(in_path),
                "-o", str(out_path),
                "-s", "4",
                "-j", j,
                "-f", "png",
                "-g", str(gpu_id),
                "-t", str(t),
                "-n", "realesr-animevideov3",
                "-m", str(REALESRGAN_MODELS),
            ]
            cwd = str(REALESRGAN_EXE.parent)
        else:
            t = self.waifu2x_tile if tile is None else tile
            j = ("1:1:1" if gpu_id < 0 else "1:2:2") if threads is None else threads
            cmd = [
                str(WAIFU2X_EXE),
                "-i", str(in_path),
                "-o", str(out_path),
                "-s", "2",
                "-j", j,
                "-f", "png",
                "-g", str(gpu_id),
                "-t", str(t),
                "-n", "-1",
                "-m", str(WAIFU2X_MODELS),
            ]
            cwd = str(WAIFU2X_EXE.parent)

        res = subprocess.run(cmd, env=self.env, capture_output=True, text=True, cwd=cwd)
        blob = (res.stderr + "\n" + res.stdout).lower()
        if res.returncode != 0 or any(
            err in blob
            for err in ("vkqueuesubmit failed", "vkwaitforfences failed", "device lost", "vk_error_device_lost")
        ):
            raise RuntimeError(
                f"{engine} failed (rc={res.returncode}, tile={t}, gpu={gpu_id}): "
                f"{res.stderr.strip()[:400]}"
            )

    def _decode_crop_fit(
        self,
        out_png: pathlib.Path,
        item: PreparedSprite,
        native_scale: int,
    ) -> np.ndarray:
        with Image.open(out_png) as im:
            up = im.convert("RGBA")
            crop_off = UPSCALE_EDGE_PAD * native_scale
            ew = item.orig_w * native_scale
            eh = item.orig_h * native_scale
            if up.width < crop_off + ew or up.height < crop_off + eh:
                raise RuntimeError(
                    f"Output {out_png.name} too small ({up.width}x{up.height}) for {item.orig_w}x{item.orig_h}@{native_scale}x"
                )
            cropped = up.crop((crop_off, crop_off, crop_off + ew, crop_off + eh))
            if native_scale == 4:
                # Same triangle filter as TM2's FilterType::Triangle (Pillow also weights colours by alpha)
                cropped = cropped.resize((item.orig_w * 2, item.orig_h * 2), Image.Resampling.BILINEAR)
            arr = np.array(cropped, dtype=np.uint8, copy=True)

        if item.fully_opaque:
            arr[:, :, 3] = 255
        return arr

    def _retry_single_sprite(self, item: PreparedSprite, engine: str) -> np.ndarray:
        """Safe single-sprite retry ladder (alternate tile sizes -> CPU fallback)."""
        native_scale = 4 if engine == "realesrgan" else 2
        self._batch_seq += 1
        sdir = self.work_root / f"retry_{self._batch_seq:05d}"
        sdir.mkdir(parents=True, exist_ok=True)
        inp = sdir / "in.png"
        outp = sdir / "out.png"
        Image.fromarray(item.prepared, mode="RGBA").save(inp, format="PNG", compress_level=1)

        attempts = (
            [(128, 0, "1:1:1"), (64, 0, "1:1:1"), (128, -1, "1:1:1")]
            if engine == "realesrgan"
            else [(128, 0, "1:1:1"), (64, 0, "1:1:1"), (200, -1, "1:1:1")]
        )
        last_err: Exception | None = None
        try:
            for tile, gpu_id, threads in attempts:
                if outp.exists():
                    outp.unlink()
                try:
                    self._run_cli(engine, inp, outp, tile=tile, gpu_id=gpu_id, threads=threads)
                    if not outp.is_file():
                        raise RuntimeError("Missing sidecar output")
                    arr = self._decode_crop_fit(outp, item, native_scale)
                    if item.has_opaque and int(arr[:, :, 3].max()) == 0:
                        raise RuntimeError(f"Zeroed alpha output on retry (tile={tile}, gpu={gpu_id})")
                    return arr
                except Exception as e:
                    last_err = e
            raise RuntimeError(f"All single-sprite retries failed for {item.key}: {last_err}")
        finally:
            shutil.rmtree(sdir, ignore_errors=True)

    def upscale_batch(self, items: list[PreparedSprite], engine: str) -> dict[Any, np.ndarray]:
        if not items:
            return {}
        native_scale = 4 if engine == "realesrgan" else 2
        self._batch_seq += 1
        bdir = self.work_root / f"b_{self._batch_seq:05d}"
        in_dir = bdir / "in"
        out_dir = bdir / "out"
        in_dir.mkdir(parents=True, exist_ok=True)
        out_dir.mkdir(parents=True, exist_ok=True)

        def _save_input(pair: tuple[int, PreparedSprite]) -> None:
            idx, it = pair
            Image.fromarray(it.prepared, mode="RGBA").save(
                in_dir / f"{idx:06d}.png", format="PNG", compress_level=1
            )

        try:
            list(self.cpu_pool.map(_save_input, enumerate(items)))
            self._run_cli(engine, in_dir, out_dir)

            def _load_one(pair: tuple[int, PreparedSprite]) -> tuple[int, np.ndarray | None]:
                idx, it = pair
                op = out_dir / f"{idx:06d}.png"
                if not op.is_file():
                    return idx, None
                arr = self._decode_crop_fit(op, it, native_scale)
                if it.has_opaque and int(arr[:, :, 3].max()) == 0:
                    return idx, None
                return idx, arr

            decoded = list(self.cpu_pool.map(_load_one, enumerate(items)))
            results: dict[Any, np.ndarray] = {}
            for idx, arr in decoded:
                it = items[idx]
                if arr is None:
                    self.alpha_retries += 1
                    arr = self._retry_single_sprite(it, engine)
                results[it.key] = arr
            return results
        except Exception:
            shutil.rmtree(bdir, ignore_errors=True)
            if len(items) == 1:
                self.alpha_retries += 1
                return {items[0].key: self._retry_single_sprite(items[0], engine)}
            self.bisect_retries += 1
            mid = len(items) // 2
            res_a = self.upscale_batch(items[:mid], engine)
            res_b = self.upscale_batch(items[mid:], engine)
            res_a.update(res_b)
            return res_a
        finally:
            shutil.rmtree(bdir, ignore_errors=True)


# ---------------------------------------------------------------------------
# Plist & FNT 2x scaling helpers
# ---------------------------------------------------------------------------
_NUM_RE = re.compile(r"-?\d+(?:\.\d+)?")
_RECT_RE = re.compile(
    r"\{\s*\{\s*(-?\d+(?:\.\d+)?)\s*,\s*(-?\d+(?:\.\d+)?)\s*\}\s*,\s*"
    r"\{\s*(-?\d+(?:\.\d+)?)\s*,\s*(-?\d+(?:\.\d+)?)\s*\}\s*\}"
)


def _scale_num_str(match: re.Match[str], factor: float = 2.0) -> str:
    s = match.group(0)
    if "." in s:
        val = float(s) * factor
        return f"{int(round(val))}" if abs(val - round(val)) < 1e-6 else f"{val:g}"
    return str(int(s) * int(factor))


def _scale_cocos_tuple_str(s: str, factor: float = 2.0) -> str:
    return _NUM_RE.sub(lambda m: _scale_num_str(m, factor), s)


def _to_xuhd_name(filename: str) -> str:
    p = pathlib.PurePosixPath(filename.replace("\\", "/"))
    stem = p.stem
    suffix = p.suffix
    if stem.endswith("-xuhd"):
        new_stem = stem
    elif stem.endswith("-uhd"):
        new_stem = stem[:-4] + "-xuhd"
    elif stem.endswith("-hd"):
        new_stem = stem[:-3] + "-xuhd"
    else:
        new_stem = stem + "-xuhd"
    parent = "" if str(p.parent) in ("", ".") else str(p.parent) + "/"
    return f"{parent}{new_stem}{suffix}"


@dataclass
class PlistFrame:
    name: str
    x: int
    y: int
    atlas_w: int
    atlas_h: int
    rotated: bool


def parse_plist_frames(plist_path: pathlib.Path) -> list[PlistFrame]:
    with open(plist_path, "rb") as f:
        data = plistlib.load(f)
    if not isinstance(data, dict) or "frames" not in data:
        return []
    out: list[PlistFrame] = []
    for name, frame in data["frames"].items():
        if not isinstance(frame, dict):
            continue
        rect_str = frame.get("textureRect") or frame.get("frame")
        if not isinstance(rect_str, str):
            continue
        m = _RECT_RE.match(rect_str.strip())
        if not m:
            continue
        x, y, rw, rh = (int(round(float(m.group(i)))) for i in range(1, 5))
        rotated = bool(frame.get("textureRotated") or frame.get("rotated"))
        aw, ah = (rh, rw) if rotated else (rw, rh)
        if aw > 0 and ah > 0:
            out.append(PlistFrame(name=name, x=x, y=y, atlas_w=aw, atlas_h=ah, rotated=rotated))
    return out


def extract_fnt_glyph_rects(fnt_path: pathlib.Path) -> list[tuple[int, int, int, int]]:
    rects: list[tuple[int, int, int, int]] = []
    try:
        text = fnt_path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return rects
    for line in text.splitlines():
        if not line.lstrip().startswith("char "):
            continue
        kv = dict(_FNT_KV_RE.findall(line))
        try:
            x = int(kv["x"]); y = int(kv["y"]); w = int(kv["width"]); h = int(kv["height"])
            if w > 0 and h > 0:
                rects.append((x, y, w, h))
        except (KeyError, ValueError):
            continue
    return rects


def scale_plist_2x(src_plist: pathlib.Path, dst_plist: pathlib.Path) -> bool:
    with open(src_plist, "rb") as f:
        data = plistlib.load(f)
    if not isinstance(data, dict) or "frames" not in data or "metadata" not in data:
        return False

    for _, fdata in data["frames"].items():
        if not isinstance(fdata, dict):
            continue
        for key in ("textureRect", "spriteOffset", "spriteSize", "spriteSourceSize"):
            if key in fdata and isinstance(fdata[key], str):
                fdata[key] = _scale_cocos_tuple_str(fdata[key], 2.0)
        for key in ("frame", "offset", "sourceColorRect", "sourceSize"):
            if key in fdata and isinstance(fdata[key], str):
                fdata[key] = _scale_cocos_tuple_str(fdata[key], 2.0)

    meta: dict[str, Any] = data["metadata"]
    if "size" in meta and isinstance(meta["size"], str):
        meta["size"] = _scale_cocos_tuple_str(meta["size"], 2.0)
    for key in ("textureFileName", "realTextureFileName"):
        if key in meta and isinstance(meta[key], str) and meta[key]:
            meta[key] = _to_xuhd_name(meta[key])

    dst_plist.parent.mkdir(parents=True, exist_ok=True)
    with open(dst_plist, "wb") as f:
        plistlib.dump(data, f, fmt=plistlib.FMT_XML, sort_keys=False)
    return True


_FNT_INT_FIELDS = {
    "info": {"size"},
    "common": {"lineHeight", "base", "scaleW", "scaleH"},
    "char": {"x", "y", "width", "height", "xoffset", "yoffset", "xadvance"},
    "kerning": {"amount"},
}
_FNT_CSV_FIELDS = {
    "info": {"padding", "spacing"},
}
_FNT_KV_RE = re.compile(r'(\w+)=("[^"]*"|\S+)')


def scale_fnt_2x(src_fnt: pathlib.Path, dst_fnt: pathlib.Path) -> bool:
    text = src_fnt.read_text(encoding="utf-8", errors="replace")
    out_lines: list[str] = []

    for line in text.splitlines():
        stripped = line.lstrip()
        if not stripped:
            out_lines.append(line)
            continue
        tag = stripped.split(None, 1)[0]

        if tag == "page":
            def _repl_page(m: re.Match[str]) -> str:
                k, v = m.group(1), m.group(2)
                if k == "file" and v.startswith('"') and v.endswith('"'):
                    return f'file="{_to_xuhd_name(v[1:-1])}"'
                return m.group(0)
            out_lines.append(_FNT_KV_RE.sub(_repl_page, line))
            continue

        int_keys = _FNT_INT_FIELDS.get(tag)
        csv_keys = _FNT_CSV_FIELDS.get(tag)
        if not int_keys and not csv_keys:
            out_lines.append(line)
            continue

        def _repl_field(m: re.Match[str]) -> str:
            k, v = m.group(1), m.group(2)
            if int_keys and k in int_keys:
                try:
                    return f"{k}={int(v) * 2}"
                except ValueError:
                    return m.group(0)
            if csv_keys and k in csv_keys:
                parts = v.split(",")
                try:
                    return f"{k}=" + ",".join(str(int(p) * 2) for p in parts)
                except ValueError:
                    return m.group(0)
            return m.group(0)

        out_lines.append(_FNT_KV_RE.sub(_repl_field, line))

    dst_fnt.parent.mkdir(parents=True, exist_ok=True)
    dst_fnt.write_text("\n".join(out_lines) + "\n", encoding="utf-8", newline="\n")
    return True


# ---------------------------------------------------------------------------
# Asset discovery & categorization
# ---------------------------------------------------------------------------
@dataclass
class TextureJob:
    base_rel: str
    src_png: pathlib.Path
    dst_png: pathlib.Path
    src_plist: pathlib.Path | None
    dst_plist: pathlib.Path | None
    src_fnt: pathlib.Path | None
    category: str   # 'pixel' | 'glow' | 'tiled' | 'icon_sheet' | 'ui_sheet' | 'font' | 'ui_standalone'
    width: int
    height: int
    pixels: int


def logical_base(rel: pathlib.Path) -> tuple[str, str]:
    stem = rel.stem
    if stem.endswith("-xuhd"):
        base, tier = stem[:-5], "xuhd"
    elif stem.endswith("-uhd"):
        base, tier = stem[:-4], "uhd"
    elif stem.endswith("-hd"):
        base, tier = stem[:-3], "hd"
    else:
        base, tier = stem, "plain"
    parent = "" if str(rel.parent) in ("", ".") else rel.parent.as_posix() + "/"
    return f"{parent}{base}", tier


def is_icon_glow_frame(frame_name: str) -> bool:
    leaf = frame_name.rsplit("/", 1)[-1].rsplit("\\", 1)[-1].lower()
    stem = leaf[:-4] if leaf.endswith(".png") else leaf
    return stem.endswith("_glow_001") or stem.endswith("_glow")


def is_icon_extra_frame(frame_name: str) -> bool:
    leaf = frame_name.rsplit("/", 1)[-1].rsplit("\\", 1)[-1].lower()
    stem = leaf[:-4] if leaf.endswith(".png") else leaf
    return stem.endswith("_extra_001")


def discover_assets(
    src_root: pathlib.Path,
    dst_root: pathlib.Path,
) -> tuple[list[TextureJob], list[tuple[pathlib.Path, pathlib.Path]]]:
    png_groups: dict[str, dict[str, pathlib.Path]] = {}
    plist_groups: dict[str, dict[str, pathlib.Path]] = {}
    fnt_groups: dict[str, dict[str, pathlib.Path]] = {}

    for p in src_root.rglob("*"):
        if not p.is_file():
            continue
        rel = p.relative_to(src_root)
        if len(rel.parts) > 1 and rel.parts[0] in SKIP_TOP_DIRS:
            continue
        ext = p.suffix.lower()
        if ext not in (".png", ".plist", ".fnt"):
            continue
        base, tier = logical_base(rel)
        if tier == "xuhd":
            continue
        leaf_low = base.rsplit("/", 1)[-1].lower()
        if leaf_low in SKIP_EXACT_BASES or any(leaf_low.startswith(pref) for pref in SKIP_BASE_PREFIXES):
            continue
        if ext == ".png":
            png_groups.setdefault(base, {})[tier] = p
        elif ext == ".plist":
            plist_groups.setdefault(base, {})[tier] = p
        elif ext == ".fnt":
            fnt_groups.setdefault(base, {})[tier] = p

    def pick_best(tiers: dict[str, pathlib.Path]) -> pathlib.Path | None:
        return tiers.get("uhd") or tiers.get("hd") or tiers.get("plain")

    valid_plists: dict[str, pathlib.Path] = {}
    for base, tiers in plist_groups.items():
        pl = pick_best(tiers)
        if not pl:
            continue
        try:
            with open(pl, "rb") as f:
                d = plistlib.load(f)
            if isinstance(d, dict) and "frames" in d and "metadata" in d:
                valid_plists[base] = pl
        except Exception:
            continue

    best_fnts: dict[str, pathlib.Path] = {}
    fnt_jobs: list[tuple[pathlib.Path, pathlib.Path]] = []
    for base, tiers in sorted(fnt_groups.items()):
        src_fnt = pick_best(tiers)
        if src_fnt:
            best_fnts[base] = src_fnt
            fnt_jobs.append((src_fnt, dst_root / f"{base}-xuhd.fnt"))

    jobs: list[TextureJob] = []
    for base, tiers in sorted(png_groups.items()):
        src_png = pick_best(tiers)
        if not src_png:
            continue
        dst_png = dst_root / f"{base}-xuhd.png"
        src_pl = valid_plists.get(base)
        dst_pl = (dst_root / f"{base}-xuhd.plist") if src_pl else None
        src_fnt = best_fnts.get(base)
        try:
            with Image.open(src_png) as im:
                w, h = im.size
        except Exception:
            continue

        leaf = base.rsplit("/", 1)[-1].lower()
        if leaf in PIXEL_ART_BASES:
            cat = "pixel"
        elif leaf in SOFT_GLOW_EXACT or any(leaf.startswith(p) for p in SOFT_GLOW_PREFIXES):
            cat = "glow"
        elif any(leaf.startswith(p) for p in TILED_WRAP_PREFIXES):
            cat = "tiled"
        elif base.startswith("icons/") and src_pl is not None:
            cat = "icon_sheet"
        elif src_fnt is not None:
            cat = "font"
        elif src_pl is not None:
            cat = "ui_sheet"
        else:
            cat = "ui_standalone"

        jobs.append(
            TextureJob(
                base_rel=base,
                src_png=src_png,
                dst_png=dst_png,
                src_plist=src_pl,
                dst_plist=dst_pl,
                src_fnt=src_fnt,
                category=cat,
                width=w,
                height=h,
                pixels=w * h,
            )
        )

    return jobs, fnt_jobs


def save_png(arr: np.ndarray, dst_path: pathlib.Path, compress_level: int = 4) -> None:
    dst_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = dst_path.with_suffix(".tmp.png")
    im = Image.fromarray(arr, mode="RGBA")
    im.save(tmp_path, format="PNG", compress_level=compress_level)
    os.replace(tmp_path, dst_path)


def write_pack_metadata(dst_root: pathlib.Path) -> None:
    pack_json = {
        "textureldr": "1.12.0",
        "name": "Vanilla Extra High (8x)",
        "id": "snix.vanilla_extra_high",
        "version": "1.1.0",
        "author": "Snix",
        "description": (
            "8x (-xuhd) vanilla Geometry Dash textures generated with the Texture-Manager-2 (0.5.1) "
            "split pipeline (Real-ESRGAN AnimeVideo v3 + contour AA for icons, Waifu2x CUNet + bimodal sharpen for UI/menus)."
        ),
    }
    (dst_root / "pack.json").write_text(json.dumps(pack_json, indent=4) + "\n", encoding="utf-8")
    # Remove any stale GJ_GameSheetIcons-xuhd.* from older builds
    for stale in ("GJ_GameSheetIcons-xuhd.png", "GJ_GameSheetIcons-xuhd.plist"):
        sp = dst_root / stale
        if sp.exists():
            sp.unlink()

    gk_icon = dst_root / "gk-icon-xuhd.png"
    if gk_icon.exists():
        with Image.open(gk_icon) as im:
            im.convert("RGBA").resize((256, 256), Image.Resampling.LANCZOS).save(dst_root / "pack.png")


# ---------------------------------------------------------------------------
# Sprite-sheet split -> batch AI -> parallel C++ TM2 finish -> exact 2x re-pack
# ---------------------------------------------------------------------------
def _extract_upright_frame(sheet_rgba: np.ndarray, fr: PlistFrame) -> np.ndarray:
    sh, sw, _ = sheet_rgba.shape
    x0 = max(0, min(sw, fr.x))
    y0 = max(0, min(sh, fr.y))
    x1 = max(x0, min(sw, fr.x + fr.atlas_w))
    y1 = max(y0, min(sh, fr.y + fr.atlas_h))
    patch = sheet_rgba[y0:y1, x0:x1, :]
    if patch.shape[0] != fr.atlas_h or patch.shape[1] != fr.atlas_w:
        padded = np.zeros((fr.atlas_h, fr.atlas_w, 4), dtype=np.uint8)
        padded[: patch.shape[0], : patch.shape[1], :] = patch
        patch = padded
    if fr.rotated:
        # Cocos2d rotated frames are stored 90 deg CW -> np.rot90(k=1) restores upright (90 deg CCW)
        return np.ascontiguousarray(np.rot90(patch, k=1))
    return np.ascontiguousarray(patch)


def _paste_frame_2x(canvas: np.ndarray, upright_2x: np.ndarray, fr: PlistFrame) -> None:
    patch = np.ascontiguousarray(np.rot90(upright_2x, k=-1)) if fr.rotated else upright_2x
    ch, cw, _ = canvas.shape
    x0 = fr.x * 2
    y0 = fr.y * 2
    x1 = min(cw, x0 + patch.shape[1])
    y1 = min(ch, y0 + patch.shape[0])
    if x1 > x0 and y1 > y0:
        canvas[y0:y1, x0:x1, :] = patch[: y1 - y0, : x1 - x0, :]


def _frame_ring(
    rect: tuple[int, int, int, int], dist: int, sheet_w: int, sheet_h: int
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """
    Pixels exactly `dist` px outside `rect` (corners included) that lie on the sheet, plus the
    nearest pixel inside `rect` for each one. Returns (ring_y, ring_x, edge_y, edge_x).
    """
    x, y, w, h = rect
    xs = np.arange(x - dist, x + w + dist)
    ys = np.arange(y - dist + 1, y + h + dist - 1)
    rx = np.concatenate([xs, xs, np.full(ys.size, x - dist), np.full(ys.size, x + w + dist - 1)])
    ry = np.concatenate([np.full(xs.size, y - dist), np.full(xs.size, y + h + dist - 1), ys, ys])
    keep = (rx >= 0) & (rx < sheet_w) & (ry >= 0) & (ry < sheet_h)
    rx, ry = rx[keep], ry[keep]
    return ry, rx, np.clip(ry, y, y + h - 1), np.clip(rx, x, x + w - 1)


def _on_sheet_rects(frames: list[PlistFrame], sheet_w: int, sheet_h: int) -> list[tuple[int, int, int, int]]:
    """Unique atlas rects, clipped to the sheet."""
    rects: dict[tuple[int, int, int, int], None] = {}
    for fr in frames:
        x0, y0 = max(0, fr.x), max(0, fr.y)
        x1, y1 = min(sheet_w, fr.x + fr.atlas_w), min(sheet_h, fr.y + fr.atlas_h)
        if x1 > x0 and y1 > y0:
            rects[(x0, y0, x1 - x0, y1 - y0)] = None
    return list(rects)


def _frame_mask(rects: list[tuple[int, int, int, int]], sheet_w: int, sheet_h: int) -> np.ndarray:
    mask = np.zeros((sheet_h, sheet_w), dtype=bool)
    for x, y, w, h in rects:
        mask[y : y + h, x : x + w] = True
    return mask


def find_extruded_rects(src_rgba: np.ndarray, frames: list[PlistFrame]) -> list[tuple[int, int, int, int]]:
    """
    Atlas rects whose edge pixels the source sheet repeats in the 1 px gutter around them.

    Vanilla sheets do this per frame for all visible edges or not at all, so most of the frame's
    non-transparent edge continuing into the gutter is a clear yes. (RGBA4444-dithered sheets can
    lose single faint pixels, so an exact match is not required.)
    """
    sh, sw, _ = src_rgba.shape
    rects = _on_sheet_rects(frames, sw, sh)
    inside = _frame_mask(rects, sw, sh)
    alpha = src_rgba[:, :, 3]
    out: list[tuple[int, int, int, int]] = []
    for rect in rects:
        ry, rx, ey, ex = _frame_ring(rect, 1, sw, sh)
        gutter = ~inside[ry, rx]
        edge_visible = (alpha[ey, ex] > 0) & gutter
        # Judge by clearly visible edge pixels when there are any, else by the faint ones.
        solid = edge_visible & (alpha[ey, ex] >= 64)
        judged = solid if solid.any() else edge_visible
        total = int(np.count_nonzero(judged))
        if total and int(np.count_nonzero(judged & (alpha[ry, rx] > 0))) * 2 > total:
            out.append(rect)
    return out


def extrude_frame_gutters(canvas: np.ndarray, src_rgba: np.ndarray, frames: list[PlistFrame]) -> int:
    """
    Repeats frame edges `GUTTER_EXTRUDE_PX` px into the gutters of the 2x `canvas`, for exactly the
    frames where the 1x source sheet does it. Never writes inside any frame's rect, and where two
    borders meet the nearer frame wins. Returns the number of extruded frames.
    """
    sh, sw, _ = src_rgba.shape
    ch, cw, _ = canvas.shape
    if (ch, cw) != (sh * 2, sw * 2):
        raise ValueError(f"canvas is {cw}x{ch}, expected {sw * 2}x{sh * 2}")
    extruded = find_extruded_rects(src_rgba, frames)
    if not extruded:
        return 0
    taken = _frame_mask([(x * 2, y * 2, w * 2, h * 2) for x, y, w, h in _on_sheet_rects(frames, sw, sh)], cw, ch)
    for dist in range(1, GUTTER_EXTRUDE_PX + 1):
        for x, y, w, h in extruded:
            ry, rx, ey, ex = _frame_ring((x * 2, y * 2, w * 2, h * 2), dist, cw, ch)
            free = ~taken[ry, rx]
            ry, rx = ry[free], rx[free]
            canvas[ry, rx] = canvas[ey[free], ex[free]]
            taken[ry, rx] = True
    return len(extruded)


def upscale_glow_lanczos_2x(tm2: Tm2FinishLib, upright: np.ndarray) -> np.ndarray:
    h, w, _ = upright.shape
    alpha = upright[:, :, 3]
    if int(alpha.max()) == 0:
        return np.zeros((h * 2, w * 2, 4), dtype=np.uint8)
    bled = tm2.bleed_rgba(upright, max_passes=6)
    rgb_2x = np.asarray(
        Image.fromarray(bled[:, :, :3], mode="RGB").resize((w * 2, h * 2), Image.Resampling.LANCZOS),
        dtype=np.uint8,
    )
    a_2x = np.asarray(
        Image.fromarray(alpha, mode="L").resize((w * 2, h * 2), Image.Resampling.LANCZOS),
        dtype=np.uint8,
    )
    out = np.empty((h * 2, w * 2, 4), dtype=np.uint8)
    out[:, :, :3] = rgb_2x
    out[:, :, 3] = a_2x
    zero = a_2x <= 1
    out[zero] = 0
    return out


def process_icon_sheets_batched(
    jobs: list[TextureJob],
    tm2: Tm2FinishLib,
    runner: Tm2SidecarRunner,
    cpu_pool: ThreadPoolExecutor,
    save_pool: ThreadPoolExecutor,
    compress_level: int,
    sprites_per_batch: int = 192,
) -> tuple[int, list[str]]:
    """
    Processes icon sheets in multi-sheet groups so `realesrgan-ncnn-vulkan` keeps the
    AnimeVideo v3 model loaded across ~192 icon frames per invocation (~10x faster!).
    """
    errors: list[str] = []
    done = 0
    t0 = time.perf_counter()

    @dataclass
    class _SheetState:
        job: TextureJob
        src_rgba: np.ndarray
        frames: list[PlistFrame]
        canvas: np.ndarray
        frames_by_key: dict[tuple[int, int, int, int, bool], list[PlistFrame]]
        extra_by_key: dict[tuple[int, int, int, int, bool], bool]

    # Group icon sheets into super-batches of ~sprites_per_batch non-glow sprites
    pending_sheets: list[_SheetState] = []
    pending_ai: list[PreparedSprite] = []
    pending_saves: list[tuple[str, Future[None]]] = []

    def drain_saves(max_pending: int) -> None:
        nonlocal done
        while len(pending_saves) > max_pending:
            base_rel, fut = pending_saves.pop(0)
            try:
                fut.result()
                done += 1
            except Exception as e:
                errors.append(f"Icon save failed ({base_rel}): {e}")

    def flush_group() -> None:
        """Upscales, re-packs and saves the pending sheets. Never raises; always empties the group."""
        if not pending_sheets:
            return
        # A sheet leaves this set once its save is queued; whatever is left on failure is reported.
        unsaved = {st.job.base_rel for st in pending_sheets}
        try:
            if pending_ai:
                ai_results = runner.upscale_batch(pending_ai, engine="realesrgan")

                def _finish_icon_item(item: PreparedSprite) -> tuple[Any, np.ndarray]:
                    sheet_idx, rect_key = item.key
                    is_extra = pending_sheets[sheet_idx].extra_by_key[rect_key]
                    fin = tm2.finish_sprite(ai_results[item.key], is_icon=True, is_extra=is_extra)
                    return item.key, fin

                finished = list(cpu_pool.map(_finish_icon_item, pending_ai))
                for (sheet_idx, rect_key), fin_arr in finished:
                    st = pending_sheets[sheet_idx]
                    for fr in st.frames_by_key[rect_key]:
                        _paste_frame_2x(st.canvas, fin_arr, fr)

            for st in pending_sheets:
                extrude_frame_gutters(st.canvas, st.src_rgba, st.frames)
                pending_saves.append(
                    (st.job.base_rel, save_pool.submit(save_png, st.canvas, st.job.dst_png, compress_level))
                )
                unsaved.discard(st.job.base_rel)
        except Exception as e:
            for base_rel in sorted(unsaved):
                errors.append(f"Icon sheet failed ({base_rel}): {e}")
        finally:
            pending_sheets.clear()
            pending_ai.clear()
        drain_saves(24)

    def _prepare_sheet(job: TextureJob) -> tuple[TextureJob, np.ndarray, list[PlistFrame]]:
        with Image.open(job.src_png) as im:
            rgba = np.array(im.convert("RGBA"), dtype=np.uint8, copy=True)
        frames = parse_plist_frames(job.src_plist) if job.src_plist else []
        return job, rgba, frames

    # Load & prep icon sheets in chunks
    for idx, job in enumerate(jobs, 1):
        try:
            _, rgba, frames = _prepare_sheet(job)
            sh, sw, _ = rgba.shape
            canvas = np.zeros((sh * 2, sw * 2, 4), dtype=np.uint8)
            frames_by_key: dict[tuple[int, int, int, int, bool], list[PlistFrame]] = {}
            extra_by_key: dict[tuple[int, int, int, int, bool], bool] = {}

            for fr in frames:
                rk = (fr.x, fr.y, fr.atlas_w, fr.atlas_h, fr.rotated)
                frames_by_key.setdefault(rk, []).append(fr)
                if is_icon_extra_frame(fr.name):
                    extra_by_key[rk] = True
                else:
                    extra_by_key.setdefault(rk, False)

            # Queue the sheet only once all of its frames are prepared, so a sheet that fails halfway
            # is never saved with missing frames.
            sheet_idx = len(pending_sheets)
            sheet_ai: list[PreparedSprite] = []

            for rk, fr_list in frames_by_key.items():
                rep = fr_list[0]
                upright = _extract_upright_frame(rgba, rep)
                if all(is_icon_glow_frame(f.name) for f in fr_list):
                    glow_2x = upscale_glow_lanczos_2x(tm2, upright)
                    for fr in fr_list:
                        _paste_frame_2x(canvas, glow_2x, fr)
                    continue

                a = upright[:, :, 3]
                if int(a.max()) == 0:
                    continue
                bled = tm2.bleed_rgba(upright, max_passes=20)
                prep = pad_replicate_align8(bled, UPSCALE_EDGE_PAD)
                sheet_ai.append(
                    PreparedSprite(
                        key=(sheet_idx, rk),
                        orig_w=upright.shape[1],
                        orig_h=upright.shape[0],
                        has_opaque=bool(int(a.max()) > 20),
                        fully_opaque=bool(int(a.min()) == 255),
                        prepared=prep,
                    )
                )

            pending_sheets.append(
                _SheetState(
                    job=job,
                    src_rgba=rgba,
                    frames=frames,
                    canvas=canvas,
                    frames_by_key=frames_by_key,
                    extra_by_key=extra_by_key,
                )
            )
            pending_ai.extend(sheet_ai)

            if len(pending_ai) >= sprites_per_batch:
                flush_group()
                elapsed = time.perf_counter() - t0
                rate = idx / max(elapsed, 1e-6)
                eta = (len(jobs) - idx) / max(rate, 1e-6)
                print(
                    f"  [Icons] {idx}/{len(jobs)} sheets ({idx/len(jobs)*100:5.1f}%) "
                    f"| {rate:.1f} icons/s | elapsed {elapsed:.0f}s | ETA {eta:.0f}s",
                    flush=True,
                )
        except Exception as e:
            errors.append(f"Icon sheet failed ({job.base_rel}): {e}")

    flush_group()
    drain_saves(0)

    print(f"  [Icons] Finished {done}/{len(jobs)} icon sheets in {time.perf_counter()-t0:.1f}s.", flush=True)
    return done, errors


def process_ui_sheets(
    jobs: list[TextureJob],
    tm2: Tm2FinishLib,
    runner: Tm2SidecarRunner,
    cpu_pool: ThreadPoolExecutor,
    save_pool: ThreadPoolExecutor,
    compress_level: int,
    sprites_per_batch: int = 128,
) -> tuple[int, list[str]]:
    """
    Processes each menu/UI/gamesheet sprite-by-sprite via Waifu2x CUNet (-t 200)
    + TM2 bimodal edge sharpen (1.0), then re-packs into exact 2x atlas slots.
    """
    errors: list[str] = []
    done = 0
    t0 = time.perf_counter()
    pending_saves: list[tuple[str, Future[None]]] = []

    def drain_saves(max_pending: int) -> None:
        nonlocal done
        while len(pending_saves) > max_pending:
            base_rel, fut = pending_saves.pop(0)
            try:
                fut.result()
                done += 1
            except Exception as e:
                errors.append(f"UI sheet save failed ({base_rel}): {e}")

    # Largest sheets first
    ordered = sorted(jobs, key=lambda j: -j.pixels)
    for idx, job in enumerate(ordered, 1):
        ts = time.perf_counter()
        try:
            with Image.open(job.src_png) as im:
                rgba = np.array(im.convert("RGBA"), dtype=np.uint8, copy=True)
            frames = parse_plist_frames(job.src_plist) if job.src_plist else []
            sh, sw, _ = rgba.shape
            canvas = np.zeros((sh * 2, sw * 2, 4), dtype=np.uint8)

            frames_by_key: dict[tuple[int, int, int, int, bool], list[PlistFrame]] = {}
            for fr in frames:
                rk = (fr.x, fr.y, fr.atlas_w, fr.atlas_h, fr.rotated)
                frames_by_key.setdefault(rk, []).append(fr)

            rk_list = list(frames_by_key.keys())

            def _prep_one(rk: tuple[int, int, int, int, bool]) -> PreparedSprite | None:
                rep = frames_by_key[rk][0]
                upright = _extract_upright_frame(rgba, rep)
                a = upright[:, :, 3]
                if int(a.max()) == 0:
                    return None
                bled = tm2.bleed_rgba(upright, max_passes=20)
                prep = pad_replicate_align8(bled, UPSCALE_EDGE_PAD)
                return PreparedSprite(
                    key=rk,
                    orig_w=upright.shape[1],
                    orig_h=upright.shape[0],
                    has_opaque=bool(int(a.max()) > 20),
                    fully_opaque=bool(int(a.min()) == 255),
                    prepared=prep,
                )

            prepped = [p for p in cpu_pool.map(_prep_one, rk_list) if p is not None]

            # Run Waifu2x in chunks of `sprites_per_batch` (keep huge sprites in smaller batches for VRAM)
            ai_results: dict[Any, np.ndarray] = {}
            chunk: list[PreparedSprite] = []
            chunk_mp = 0.0
            for item in prepped:
                mp = (item.prepared.shape[0] * item.prepared.shape[1]) / 1e6
                if chunk and (len(chunk) >= sprites_per_batch or chunk_mp + mp > 18.0):
                    ai_results.update(runner.upscale_batch(chunk, engine="waifu2x"))
                    chunk = []
                    chunk_mp = 0.0
                chunk.append(item)
                chunk_mp += mp
            if chunk:
                ai_results.update(runner.upscale_batch(chunk, engine="waifu2x"))

            # Finish all sprites in parallel on CPU threads
            def _finish_ui(item: PreparedSprite) -> tuple[Any, np.ndarray]:
                return item.key, tm2.finish_sprite(ai_results[item.key], is_icon=False, is_extra=False)

            for rk, fin_arr in cpu_pool.map(_finish_ui, prepped):
                for fr in frames_by_key[rk]:
                    _paste_frame_2x(canvas, fin_arr, fr)

            extrude_frame_gutters(canvas, rgba, frames)
            pending_saves.append((job.base_rel, save_pool.submit(save_png, canvas, job.dst_png, compress_level)))
            drain_saves(6)

            print(
                f"  [UI Sheet {idx}/{len(ordered)}] {job.base_rel} "
                f"({sw}x{sh} -> {sw*2}x{sh*2}, {len(prepped)} sprites) in {time.perf_counter()-ts:.1f}s",
                flush=True,
            )
        except Exception as e:
            errors.append(f"UI sheet failed ({job.base_rel}): {e}")

    drain_saves(0)

    print(f"  [UI Sheets] Finished {done}/{len(ordered)} sheets in {time.perf_counter()-t0:.1f}s.", flush=True)
    return done, errors


def process_whole_waifu2x_jobs(
    label: str,
    jobs: list[TextureJob],
    tm2: Tm2FinishLib,
    runner: Tm2SidecarRunner,
    cpu_pool: ThreadPoolExecutor,
    save_pool: ThreadPoolExecutor,
    compress_level: int,
    max_batch_mp: float = 16.0,
    max_batch_count: int = 32,
) -> tuple[int, list[str]]:
    """Processes standalone UI textures, fonts (glyph-bleed), and seamless tiled BGs/grounds via Waifu2x."""
    errors: list[str] = []
    done = 0
    t0 = time.perf_counter()
    pending_saves: list[Future[None]] = []
    ordered = sorted(jobs, key=lambda j: -j.pixels)

    job_map = {j.base_rel: j for j in ordered}

    def _prep_whole(job: TextureJob) -> PreparedSprite:
        with Image.open(job.src_png) as im:
            rgba = np.array(im.convert("RGBA"), dtype=np.uint8, copy=True)
        a = rgba[:, :, 3]
        fully_opaque = bool(int(a.min()) == 255)
        has_opaque = bool(int(a.max()) > 20)
        wrap_x = (job.category == "tiled")
        if not fully_opaque:
            if job.category == "font" and job.src_fnt is not None:
                glyphs = extract_fnt_glyph_rects(job.src_fnt)
                bled = bleed_clamped_rects(tm2, rgba, glyphs, passes=4) if glyphs else tm2.bleed_rgba(rgba, 20)
            else:
                bled = tm2.bleed_rgba(rgba, max_passes=20)
        else:
            bled = rgba
        prep = pad_replicate_align8(bled, UPSCALE_EDGE_PAD, wrap_x=wrap_x)
        return PreparedSprite(
            key=job.base_rel,
            orig_w=rgba.shape[1],
            orig_h=rgba.shape[0],
            has_opaque=has_opaque,
            fully_opaque=fully_opaque,
            prepared=prep,
            wrap_x=wrap_x,
        )

    i = 0
    while i < len(ordered):
        batch_jobs: list[TextureJob] = []
        mp_sum = 0.0
        while i < len(ordered):
            j = ordered[i]
            mp = j.pixels / 1e6
            if batch_jobs and (len(batch_jobs) >= max_batch_count or mp_sum + mp > max_batch_mp):
                break
            batch_jobs.append(j)
            mp_sum += mp
            i += 1

        try:
            prepped = list(cpu_pool.map(_prep_whole, batch_jobs))
            ai_results = runner.upscale_batch(prepped, engine="waifu2x")

            def _finish_one(item: PreparedSprite) -> tuple[TextureJob, np.ndarray]:
                fin = tm2.finish_sprite(ai_results[item.key], is_icon=False, is_extra=False)
                if item.fully_opaque:
                    fin[:, :, 3] = 255
                return job_map[item.key], fin

            for job, fin_arr in cpu_pool.map(_finish_one, prepped):
                pending_saves.append(save_pool.submit(save_png, fin_arr, job.dst_png, compress_level))
                done += 1
            while len(pending_saves) > 12:
                pending_saves.pop(0).result()

            elapsed = time.perf_counter() - t0
            print(
                f"  [{label}] {done}/{len(ordered)} ({done/len(ordered)*100:5.1f}%) "
                f"| elapsed {elapsed:.0f}s | last={batch_jobs[-1].base_rel}",
                flush=True,
            )
        except Exception as e:
            errors.append(f"{label} batch failed ({batch_jobs[0].base_rel}..): {e}")

    for fut in pending_saves:
        try:
            fut.result()
        except Exception as e:
            errors.append(f"{label} save failed: {e}")

    print(f"  [{label}] Finished {done}/{len(ordered)} in {time.perf_counter()-t0:.1f}s.", flush=True)
    return done, errors


def process_fast_jobs(
    jobs: list[TextureJob],
    tm2: Tm2FinishLib,
    save_pool: ThreadPoolExecutor,
    compress_level: int,
) -> tuple[int, list[str]]:
    """Processes pixel art (2x nearest) and soft glow/fire assets (frame-clamped bleed + Lanczos 2x)."""
    errors: list[str] = []
    done = 0
    t0 = time.perf_counter()

    def _run_one(job: TextureJob) -> None:
        with Image.open(job.src_png) as im:
            rgba = np.array(im.convert("RGBA"), dtype=np.uint8, copy=True)
        h, w, _ = rgba.shape
        if job.category == "pixel":
            up = np.asarray(
                Image.fromarray(rgba, mode="RGBA").resize((w * 2, h * 2), Image.Resampling.NEAREST),
                dtype=np.uint8,
            )
        else:
            alpha = rgba[:, :, 3]
            if int(alpha.min()) == 255:
                rgb_2x = np.asarray(
                    Image.fromarray(rgba[:, :, :3], mode="RGB").resize((w * 2, h * 2), Image.Resampling.LANCZOS),
                    dtype=np.uint8,
                )
                up = np.empty((h * 2, w * 2, 4), dtype=np.uint8)
                up[:, :, :3] = rgb_2x
                up[:, :, 3] = 255
            else:
                if job.src_plist:
                    frames = parse_plist_frames(job.src_plist)
                    rects = [(f.x, f.y, f.atlas_w, f.atlas_h) for f in frames]
                    bled = bleed_clamped_rects(tm2, rgba, rects, passes=4)
                else:
                    bled = tm2.bleed_rgba(rgba, max_passes=6)
                rgb_2x = np.asarray(
                    Image.fromarray(bled[:, :, :3], mode="RGB").resize((w * 2, h * 2), Image.Resampling.LANCZOS),
                    dtype=np.uint8,
                )
                a_2x = np.asarray(
                    Image.fromarray(alpha, mode="L").resize((w * 2, h * 2), Image.Resampling.LANCZOS),
                    dtype=np.uint8,
                )
                up = np.empty((h * 2, w * 2, 4), dtype=np.uint8)
                up[:, :, :3] = rgb_2x
                up[:, :, 3] = a_2x
                up[a_2x <= 1] = 0
        save_png(up, job.dst_png, compress_level)

    futs = [(save_pool.submit(_run_one, j), j) for j in jobs]
    for fut, j in futs:
        try:
            fut.result()
            done += 1
        except Exception as e:
            errors.append(f"Fast job failed ({j.base_rel}): {e}")
    print(f"  [Pixel+Glow] Finished {done}/{len(jobs)} in {time.perf_counter()-t0:.1f}s.", flush=True)
    return done, errors


def patch_existing_gutters(
    jobs: list[TextureJob], save_pool: ThreadPoolExecutor, compress_level: int, backup_dir: pathlib.Path | None
) -> tuple[int, int, list[str]]:
    """
    Adds the gutter extrusion to already generated sheets. Pixels inside frame rects are left as they
    are, and sheets that already have it are not rewritten. Returns (patched, unchanged, errors).
    """

    def _patch_one(job: TextureJob) -> bool:
        with Image.open(job.src_png) as im:
            src = np.array(im.convert("RGBA"), dtype=np.uint8, copy=True)
        frames = parse_plist_frames(job.src_plist) if job.src_plist else []
        with Image.open(job.dst_png) as im:
            if im.mode != "RGBA":
                raise ValueError(f"expected an RGBA image, got {im.mode}")
            before = np.array(im, dtype=np.uint8, copy=True)
        canvas = before.copy()
        if extrude_frame_gutters(canvas, src, frames) == 0 or np.array_equal(canvas, before):
            return False
        if backup_dir is not None:
            backup = backup_dir / f"{job.base_rel}-xuhd.png"
            backup.parent.mkdir(parents=True, exist_ok=True)
            if not backup.exists():
                shutil.copy2(job.dst_png, backup)
        save_png(canvas, job.dst_png, compress_level)
        return True

    patched = unchanged = 0
    errors: list[str] = []
    futs = [(job, save_pool.submit(_patch_one, job)) for job in jobs]
    for job, fut in futs:
        try:
            if fut.result():
                patched += 1
            else:
                unchanged += 1
        except Exception as e:
            errors.append(f"Gutter patch failed ({job.base_rel}): {e}")
    return patched, unchanged, errors


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Upscale Geometry Dash textures to 8x (-xuhd) using the TM2 (0.5.1) split pipeline."
    )
    parser.add_argument("--src", type=pathlib.Path, default=DEFAULT_GD_RESOURCES)
    parser.add_argument("--dst", type=pathlib.Path, default=DEFAULT_OUTPUT_PACK)
    parser.add_argument("--workers", type=int, default=min(16, os.cpu_count() or 8))
    parser.add_argument("--compress-level", type=int, default=4)
    parser.add_argument("--waifu2x-tile", type=int, default=200)
    parser.add_argument("--realesrgan-tile", type=int, default=128)
    parser.add_argument("--skip-existing", action="store_true", default=False)
    parser.add_argument("--no-skip-existing", dest="skip_existing", action="store_false")
    parser.add_argument(
        "--patch-gutters",
        action="store_true",
        help="only add gutter extrusion to the sheets already in --dst (no AI upscaling)",
    )
    parser.add_argument(
        "--backup-dir", type=pathlib.Path, default=None, help="with --patch-gutters: keep the original PNGs here"
    )
    args = parser.parse_args()

    t_start = time.perf_counter()
    if args.patch_gutters:
        jobs, _ = discover_assets(args.src, args.dst)
        sheets = [j for j in jobs if j.category in ("icon_sheet", "ui_sheet") and j.src_plist and j.dst_png.exists()]
        # The largest sheets need ~1 GB each while they are patched, so keep this pool small.
        with ThreadPoolExecutor(max_workers=min(6, args.workers)) as save_pool:
            patched, unchanged, errors = patch_existing_gutters(
                sheets, save_pool, args.compress_level, args.backup_dir
            )
        print(
            f"[ExtraHigh TM2 0.5.1] Gutters: {patched} sheets patched, {unchanged} unchanged, "
            f"{len(errors)} errors in {time.perf_counter() - t_start:.1f}s"
        )
        for e in errors[:25]:
            print("  ERROR:", e)
        return 1 if errors else 0

    tm2 = Tm2FinishLib()
    jobs, fnt_jobs = discover_assets(args.src, args.dst)

    counts: dict[str, int] = {}
    for j in jobs:
        counts[j.category] = counts.get(j.category, 0) + 1
    total_mp = sum(j.pixels for j in jobs) / 1e6
    print(
        f"[ExtraHigh TM2 0.5.1] Discovered {len(jobs)} textures ({total_mp:.1f} input MP), "
        f"{sum(1 for j in jobs if j.src_plist)} plists, {len(fnt_jobs)} fonts."
    )
    print(f"[ExtraHigh TM2 0.5.1] Categories: {counts}")

    args.dst.mkdir(parents=True, exist_ok=True)

    # 1. Scale all .fnt and .plist descriptors immediately
    fnt_done = 0
    for src_fnt, dst_fnt in fnt_jobs:
        scale_fnt_2x(src_fnt, dst_fnt)
        fnt_done += 1

    plist_done = 0
    all_errors: list[str] = []
    for j in jobs:
        if j.src_plist and j.dst_plist:
            try:
                if scale_plist_2x(j.src_plist, j.dst_plist):
                    plist_done += 1
            except Exception as e:
                all_errors.append(f"Plist failed ({j.base_rel}): {e}")
    print(f"[ExtraHigh TM2 0.5.1] Wrote {plist_done} -xuhd.plist and {fnt_done} -xuhd.fnt descriptors.", flush=True)

    if args.skip_existing:
        before = len(jobs)
        jobs = [j for j in jobs if not j.dst_png.exists()]
        print(f"[ExtraHigh TM2 0.5.1] --skip-existing: {before - len(jobs)} skipped, {len(jobs)} remaining.")

    by_cat: dict[str, list[TextureJob]] = {}
    for j in jobs:
        by_cat.setdefault(j.category, []).append(j)

    work_root = pathlib.Path(tempfile.mkdtemp(prefix="gdxh_tm2_"))
    total_done = 0
    try:
        with (
            ThreadPoolExecutor(max_workers=args.workers) as cpu_pool,
            ThreadPoolExecutor(max_workers=min(12, args.workers)) as save_pool,
        ):
            runner = Tm2SidecarRunner(
                tm2=tm2,
                work_root=work_root,
                cpu_pool=cpu_pool,
                waifu2x_tile=args.waifu2x_tile,
                realesrgan_tile=args.realesrgan_tile,
            )
            print(f"[ExtraHigh TM2 0.5.1] Vulkan ICD: {runner.nvidia_icd or 'system default'}", flush=True)

            # A. Pixel art + Soft glow/fire (fast CPU)
            fast_jobs = by_cat.get("pixel", []) + by_cat.get("glow", [])
            if fast_jobs:
                n, errs = process_fast_jobs(fast_jobs, tm2, save_pool, args.compress_level)
                total_done += n; all_errors.extend(errs)

            # B. Icons (Real-ESRGAN AnimeVideo v3 4x->2x + TM2 icon contour AA)
            if by_cat.get("icon_sheet"):
                n, errs = process_icon_sheets_batched(
                    by_cat["icon_sheet"], tm2, runner, cpu_pool, save_pool, args.compress_level
                )
                total_done += n; all_errors.extend(errs)

            # C. Menus / UI / GameSheets (sprite-by-sprite Waifu2x CUNet + bimodal sharpen)
            if by_cat.get("ui_sheet"):
                n, errs = process_ui_sheets(
                    by_cat["ui_sheet"], tm2, runner, cpu_pool, save_pool, args.compress_level
                )
                total_done += n; all_errors.extend(errs)

            # D. Standalone UI PNGs (Waifu2x CUNet + bimodal sharpen)
            if by_cat.get("ui_standalone"):
                n, errs = process_whole_waifu2x_jobs(
                    "UI Standalone", by_cat["ui_standalone"], tm2, runner, cpu_pool, save_pool, args.compress_level
                )
                total_done += n; all_errors.extend(errs)

            # E. Bitmap Fonts (glyph-bleed + Waifu2x CUNet + bimodal sharpen)
            if by_cat.get("font"):
                n, errs = process_whole_waifu2x_jobs(
                    "Fonts", by_cat["font"], tm2, runner, cpu_pool, save_pool, args.compress_level,
                    max_batch_mp=12.0, max_batch_count=16,
                )
                total_done += n; all_errors.extend(errs)

            # F. Seamless Tiled Backgrounds / Grounds (wrap-X + Waifu2x CUNet + bimodal sharpen)
            if by_cat.get("tiled"):
                n, errs = process_whole_waifu2x_jobs(
                    "Tiled BGs", by_cat["tiled"], tm2, runner, cpu_pool, save_pool, args.compress_level,
                    max_batch_mp=12.0, max_batch_count=8,
                )
                total_done += n; all_errors.extend(errs)

            print(
                f"[ExtraHigh TM2 0.5.1] Sidecar stats: alpha_retries={runner.alpha_retries}, "
                f"bisect_retries={runner.bisect_retries}",
                flush=True,
            )
    finally:
        shutil.rmtree(work_root, ignore_errors=True)

    write_pack_metadata(args.dst)

    elapsed = time.perf_counter() - t_start
    print(
        f"[ExtraHigh TM2 0.5.1] COMPLETE in {elapsed:.1f}s: "
        f"textures={total_done}, plists={plist_done}, fonts={fnt_done}, errors={len(all_errors)}"
    )
    if all_errors:
        for e in all_errors[:25]:
            print("  ERROR:", e)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
