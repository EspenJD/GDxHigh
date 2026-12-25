#!/usr/bin/env python3
"""
Geometry Dash Extra High Quality (8x, -xuhd) Texture Pack Generator.
Powered by PyTorch CUDA + Spandrel using the StarSample V2.0 vector-cartoon super-resolution models.

Pipeline per texture category:
  - Icons (`icons/*.plist`, non-glow frames):
      Per-sprite split (de-rotated upright) -> clean RGB bleed + edge padding
      -> `2x_StarSample_V2.0_HQ` (HAT Transformer, bfloat16) on RGB + separate AI Alpha pass
         (constant-RGB secondary/extra layers skip RGB pass; achromatic sprites get exact grayscale lock)
      -> clean transparent-pixel RGB bleed + exact in-place 2x spritesheet re-packing + 2 px gutter extrusion.
  - Icon glow frames (`*_glow_001.png`):
      Clean RGB bleed + smooth Lanczos 2x (preserves soft radial falloff & exact alignment).
  - Menus, UI & GameSheets (`GJ_GameSheet*`, `GJ_LaunchSheet`, `GJ_ShopSheet*`, `PlayerExplosion_*`,
    standalone UI PNGs):
      Per-sprite split (for sheets) -> clean RGB bleed + edge padding
      -> `2x_StarSample_V2.0` (ESRGAN fp16 in balanced mode, or `2x_StarSample_V2.0_HQ` HAT bf16 with `--mode hq`)
         on RGB + separate AI Alpha pass + automatic grayscale lock on achromatic sprites
      -> exact in-place 2x re-packing + 2 px gutter extrusion.
  - Bitmap Fonts (`*Font*.png` + `.fnt`):
      Glyph-rect-clamped RGB bleed -> StarSample V2.0 RGB + Alpha pass + grayscale lock on monochrome fonts
      + exact 2x `-xuhd.fnt`.
  - Seamless tiled backgrounds & grounds (`game_bg_*`, `groundSquare_*`, `fg_*`):
      Horizontal wrap-pad + vertical edge-pad -> StarSample V2.0 (100% seamless horizontal tiling;
      fully opaque sheets skip the alpha pass).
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
import sys
import time
import urllib.request
from dataclasses import dataclass
from typing import Any

import numpy as np
from PIL import Image
import spandrel
import torch


TOOLS_DIR = pathlib.Path(__file__).resolve().parent
BIN_DIR = TOOLS_DIR / "bin"
WEIGHTS_DIR = TOOLS_DIR / "weights"
TM2_FINISH_DLL = BIN_DIR / "tm2_finish.dll"

STARSAMPLE_HQ_PATH = WEIGHTS_DIR / "2x_StarSample_V2.0_HQ.safetensors"
STARSAMPLE_HQ_URL = (
    "https://github.com/Derpiesaurus/models/releases/download/v2.0_HQ/2x_StarSample_V2.0_HQ.safetensors"
)
STARSAMPLE_V2_PATH = WEIGHTS_DIR / "2x_StarSample_V2.0.safetensors"
STARSAMPLE_V2_URL = (
    "https://github.com/Derpiesaurus/models/releases/download/v2.0/2x_StarSample_V2.0.safetensors"
)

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
# Fast Transparent-Pixel RGB Bleed (C++ DLL if present, NumPy fallback)
# ---------------------------------------------------------------------------
class FastBleedLib:
    def __init__(self, dll_path: pathlib.Path = TM2_FINISH_DLL):
        self._dll = None
        if dll_path.is_file():
            try:
                dll = ctypes.CDLL(str(dll_path))
                dll.tm2_bleed_transparent_rgb.argtypes = [
                    ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int
                ]
                dll.tm2_bleed_transparent_rgb.restype = None
                self._dll = dll
            except OSError:
                self._dll = None

    def bleed_rgba(self, rgba: np.ndarray, max_passes: int = 16) -> np.ndarray:
        arr = np.ascontiguousarray(rgba, dtype=np.uint8).copy()
        h, w, _ = arr.shape
        if w <= 0 or h <= 0:
            return arr
        if self._dll is not None:
            self._dll.tm2_bleed_transparent_rgb(arr.ctypes.data, int(w), int(h), int(max_passes))
            return arr
        # Pure-NumPy 8-neighbor BFS bleed fallback
        alpha = arr[:, :, 3]
        valid = alpha > 8
        if valid.all() or not valid.any():
            return arr
        rgb = arr[:, :, :3].astype(np.float32)
        for _ in range(max_passes):
            if valid.all():
                break
            acc = np.zeros_like(rgb)
            cnt = np.zeros(valid.shape, dtype=np.float32)
            for dy in (-1, 0, 1):
                for dx in (-1, 0, 1):
                    if dy == 0 and dx == 0:
                        continue
                    ys0, ys1 = max(0, -dy), min(h, h - dy)
                    xs0, xs1 = max(0, -dx), min(w, w - dx)
                    yd0, yd1 = max(0, dy), min(h, h + dy)
                    xd0, xd1 = max(0, dx), min(w, w + dx)
                    v = valid[ys0:ys1, xs0:xs1]
                    acc[yd0:yd1, xd0:xd1] += rgb[ys0:ys1, xs0:xs1] * v[:, :, None]
                    cnt[yd0:yd1, xd0:xd1] += v
            fill = (~valid) & (cnt > 0)
            if not fill.any():
                break
            rgb[fill] = acc[fill] / cnt[fill, None]
            valid |= fill
        arr[:, :, :3] = np.clip(np.round(rgb), 0, 255).astype(np.uint8)
        return arr


def bleed_clamped_rects(
    bleeder: FastBleedLib,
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
        out[y0:y1, x0:x1, :] = bleeder.bleed_rgba(sub, max_passes=passes)
    return bleeder.bleed_rgba(out, max_passes=1)


# ---------------------------------------------------------------------------
# Color / Grayscale / Constant-RGB Analysis Helpers
# ---------------------------------------------------------------------------
def analyze_source_rgba(rgba: np.ndarray) -> tuple[bool, bool, bool, tuple[int, int, int] | None]:
    """
    Returns (is_empty, fully_opaque, is_grayscale, constant_rgb_or_None).
    - constant_rgb_or_None is set when all visible pixels (alpha > 8) share virtually the same RGB
      (e.g. pure-white GD secondary/extra icon layers), allowing us to skip the RGB neural pass.
    """
    alpha = rgba[:, :, 3]
    amax = int(alpha.max())
    if amax == 0:
        return True, False, True, (0, 0, 0)
    amin = int(alpha.min())
    fully_opaque = (amin == 255)
    vis = rgba[alpha > 8, :3]
    if len(vis) == 0:
        vis = rgba[alpha > 0, :3]
    if len(vis) == 0:
        return True, False, True, (0, 0, 0)

    c_min = vis.min(axis=0).astype(int)
    c_max = vis.max(axis=0).astype(int)
    if int((c_max - c_min).max()) <= 2:
        med = np.round(np.median(vis, axis=0)).astype(int)
        const_rgb = (int(med[0]), int(med[1]), int(med[2]))
        is_gray = (max(const_rgb) - min(const_rgb)) <= 2
        return False, fully_opaque, is_gray, const_rgb

    chroma = np.max(vis, axis=1).astype(int) - np.min(vis, axis=1).astype(int)
    is_gray = int(chroma.max()) <= 2
    return False, fully_opaque, is_gray, None


def enforce_grayscale_rgb(rgb: np.ndarray) -> np.ndarray:
    luma = np.clip(
        np.round(0.299 * rgb[:, :, 0] + 0.587 * rgb[:, :, 1] + 0.114 * rgb[:, :, 2]),
        0,
        255,
    ).astype(np.uint8)
    return np.stack([luma, luma, luma], axis=-1)


def pad_for_model(arr: np.ndarray, pad: int = UPSCALE_EDGE_PAD, wrap_x: bool = False) -> np.ndarray:
    if wrap_x:
        x_pad = np.pad(arr, ((0, 0), (pad, pad), (0, 0)), mode="wrap")
        return np.pad(x_pad, ((pad, pad), (0, 0), (0, 0)), mode="edge")
    return np.pad(arr, ((pad, pad), (pad, pad), (0, 0)), mode="edge")


# ---------------------------------------------------------------------------
# Spandrel PyTorch CUDA Engine for StarSample V2.0 (HQ HAT & V2 ESRGAN)
# ---------------------------------------------------------------------------
def ensure_weight(path: pathlib.Path, url: str) -> pathlib.Path:
    if path.is_file() and path.stat().st_size > 1_000_000:
        return path
    path.parent.mkdir(parents=True, exist_ok=True)
    print(f"[ExtraHigh] Downloading {path.name} ...", flush=True)
    req = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
    with urllib.request.urlopen(req, timeout=120) as resp:
        data = resp.read()
    tmp = path.with_suffix(".tmp")
    tmp.write_bytes(data)
    os.replace(tmp, path)
    print(f"[ExtraHigh] Downloaded {path.name} ({len(data) / 1e6:.1f} MB)", flush=True)
    return path


class StarSampleEngine:
    """
    Loads one StarSample V2.0 model at a time on CUDA and upscales arbitrary HxWx3 uint8 arrays
    with:
      - Exact HAT window-size alignment (multiple of 16)
      - Smooth linear-feathered overlapping tiling for large images (zero tile seams!)
      - Fast constant-tile bypass (empty/solid tiles take 0 ms)
      - Proper precision: bfloat16 for HAT (prevents FP16 attention overflow), float16 for ESRGAN
    """

    def __init__(self, device: torch.device | None = None):
        if device is None:
            device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
        self.device = device
        if self.device.type == "cuda":
            # Keep cudnn.benchmark OFF: sprite sheets contain hundreds of distinct (H, W) shapes,
            # and per-shape cuDNN autotuning across 100+ Conv2d layers stalls ESRGAN 50x.
            torch.backends.cudnn.benchmark = False
        self._active_name: str | None = None
        self._model: torch.nn.Module | None = None
        self._dtype: torch.dtype = torch.float32
        self._tile_size: int = 256
        self._tile_overlap: int = 32
        self._align: int = 16
        self.gpu_passes: int = 0
        self.skipped_const_passes: int = 0

    def load(self, variant: str) -> None:
        """variant: 'hq' (2x_StarSample_V2.0_HQ HAT) or 'v2' (2x_StarSample_V2.0 ESRGAN)."""
        if self._active_name == variant and self._model is not None:
            return
        self.unload()
        if variant == "hq":
            wpath = ensure_weight(STARSAMPLE_HQ_PATH, STARSAMPLE_HQ_URL)
            dtype = torch.bfloat16 if self.device.type == "cuda" else torch.float32
            tile_size = 256
            tile_overlap = 32
            align = 16
        elif variant == "v2":
            wpath = ensure_weight(STARSAMPLE_V2_PATH, STARSAMPLE_V2_URL)
            dtype = torch.float16 if self.device.type == "cuda" else torch.float32
            tile_size = 512
            tile_overlap = 32
            align = 4
        else:
            raise ValueError(f"Unknown StarSample variant: {variant}")

        t0 = time.perf_counter()
        desc = spandrel.ModelLoader(device=self.device).load_from_file(wpath)
        model = desc.model.eval().to(device=self.device, dtype=dtype)
        self._active_name = variant
        self._model = model
        self._dtype = dtype
        self._tile_size = tile_size
        self._tile_overlap = tile_overlap
        self._align = align
        print(
            f"[ExtraHigh] Loaded {wpath.name} ({variant}, {dtype}, tile={tile_size}) "
            f"on {self.device} in {time.perf_counter() - t0:.2f}s",
            flush=True,
        )

    def unload(self) -> None:
        self._model = None
        self._active_name = None
        if self.device.type == "cuda":
            torch.cuda.empty_cache()

    def _infer_tensor_tile(self, rgb_u8: np.ndarray) -> np.ndarray:
        """Infer a single tile HxWx3 uint8 -> (2H)x(2W)x3 uint8, aligning dims to self._align."""
        assert self._model is not None
        h, w, _ = rgb_u8.shape
        # Instant bypass for completely uniform tiles (e.g. solid transparent/white/black regions)
        if int(rgb_u8.max()) == int(rgb_u8.min()):
            self.skipped_const_passes += 1
            return np.full((h * 2, w * 2, 3), rgb_u8[0, 0, 0], dtype=np.uint8)
        if np.all(rgb_u8 == rgb_u8[0:1, 0:1, :]):
            self.skipped_const_passes += 1
            return np.broadcast_to(rgb_u8[0:1, 0:1, :], (h * 2, w * 2, 3)).copy()

        eh = (self._align - (h % self._align)) % self._align
        ew = (self._align - (w % self._align)) % self._align
        inp = np.pad(rgb_u8, ((0, eh), (0, ew), (0, 0)), mode="edge") if (eh or ew) else rgb_u8

        t = torch.from_numpy(np.ascontiguousarray(inp)).to(device=self.device, dtype=self._dtype)
        t = t.div_(255.0).permute(2, 0, 1).unsqueeze(0)
        with torch.inference_mode():
            out = self._model(t)
            out = out.squeeze(0).float().clamp_(0.0, 1.0).mul_(255.0).round_().byte()
            out_np = out.permute(1, 2, 0).cpu().numpy()
        self.gpu_passes += 1
        return out_np[: h * 2, : w * 2, :]

    def upscale_rgb_2x(self, rgb_u8: np.ndarray, wrap_x: bool = False) -> np.ndarray:
        """
        Upscales HxWx3 uint8 -> (2H)x(2W)x3 uint8 using border padding and (when larger than
        tile_size) linear-feathered overlapping tiles for zero seams.
        """
        h, w, _ = rgb_u8.shape
        padded = pad_for_model(rgb_u8, UPSCALE_EDGE_PAD, wrap_x=wrap_x)
        ph, pw, _ = padded.shape
        off = UPSCALE_EDGE_PAD * 2

        if ph <= self._tile_size and pw <= self._tile_size:
            up = self._infer_tensor_tile(padded)
            return up[off : off + h * 2, off : off + w * 2, :]

        tile = self._tile_size
        ov = self._tile_overlap
        stride = tile - ov

        def _tile_starts(length: int) -> list[int]:
            if length <= tile:
                return [0]
            starts = list(range(0, length - tile, stride))
            if not starts or starts[-1] + tile < length:
                starts.append(length - tile)
            return starts

        ys = _tile_starts(ph)
        xs = _tile_starts(pw)

        acc = np.zeros((ph * 2, pw * 2, 3), dtype=np.float32)
        wsum = np.zeros((ph * 2, pw * 2, 1), dtype=np.float32)

        def _axis_weight(length: int, has_prev: bool, has_next: bool, ramp: int) -> np.ndarray:
            w1d = np.ones(length, dtype=np.float32)
            r = min(ramp, length // 2)
            if r > 0:
                if has_prev:
                    w1d[:r] = np.linspace(0.0, 1.0, r, endpoint=False, dtype=np.float32) + (0.5 / r)
                if has_next:
                    w1d[-r:] = np.linspace(1.0, 0.0, r, endpoint=False, dtype=np.float32) + (0.5 / r)
            return w1d

        ramp_2x = ov * 2
        for yi, y0 in enumerate(ys):
            y1 = min(ph, y0 + tile)
            wy = _axis_weight((y1 - y0) * 2, yi > 0, yi + 1 < len(ys), ramp_2x)
            for xi, x0 in enumerate(xs):
                x1 = min(pw, x0 + tile)
                wx = _axis_weight((x1 - x0) * 2, xi > 0, xi + 1 < len(xs), ramp_2x)
                sub = padded[y0:y1, x0:x1, :]
                sub_up = self._infer_tensor_tile(sub).astype(np.float32)
                wt = (wy[:, None] * wx[None, :])[:, :, None]
                acc[y0 * 2 : y1 * 2, x0 * 2 : x1 * 2, :] += sub_up * wt
                wsum[y0 * 2 : y1 * 2, x0 * 2 : x1 * 2, :] += wt

        merged = np.clip(np.round(acc / np.maximum(wsum, 1e-6)), 0, 255).astype(np.uint8)
        return merged[off : off + h * 2, off : off + w * 2, :]

    def upscale_rgba_2x(
        self,
        rgba: np.ndarray,
        bleeder: FastBleedLib,
        wrap_x: bool = False,
        pre_bled: bool = False,
    ) -> np.ndarray:
        """
        Full clean RGBA 2x upscaling:
          1. Empty sprites -> instant zeros.
          2. Constant-RGB sprites -> skip RGB pass, run AI only on Alpha.
          3. Non-constant sprites -> bleed transparent RGB, run AI on RGB, run AI on Alpha (unless fully opaque).
          4. Automatic grayscale lock when source is achromatic -> 0 colored outline pixels.
          5. Clean RGB bleed into alpha==0 pixels -> zero OpenGL linear-filtering halos.
        """
        h, w, _ = rgba.shape
        is_empty, fully_opaque, is_gray, const_rgb = analyze_source_rgba(rgba)
        if is_empty:
            return np.zeros((h * 2, w * 2, 4), dtype=np.uint8)

        if const_rgb is not None:
            rgb_2x = np.empty((h * 2, w * 2, 3), dtype=np.uint8)
            rgb_2x[:, :, 0] = const_rgb[0]
            rgb_2x[:, :, 1] = const_rgb[1]
            rgb_2x[:, :, 2] = const_rgb[2]
        else:
            if fully_opaque or pre_bled:
                rgb_in = rgba[:, :, :3]
            else:
                rgb_in = bleeder.bleed_rgba(rgba, max_passes=16)[:, :, :3]
            rgb_2x = self.upscale_rgb_2x(rgb_in, wrap_x=wrap_x)
            if is_gray:
                rgb_2x = enforce_grayscale_rgb(rgb_2x)

        if fully_opaque:
            alpha_2x = np.full((h * 2, w * 2), 255, dtype=np.uint8)
        else:
            a3 = np.repeat(rgba[:, :, 3:4], 3, axis=2)
            a_up = self.upscale_rgb_2x(a3, wrap_x=wrap_x)
            alpha_2x = np.clip(
                np.round(0.299 * a_up[:, :, 0] + 0.587 * a_up[:, :, 1] + 0.114 * a_up[:, :, 2]),
                0,
                255,
            ).astype(np.uint8)
            # Clean tiny AI alpha floor noise so truly empty pixels stay 0
            alpha_2x[alpha_2x <= 2] = 0

        out = np.empty((h * 2, w * 2, 4), dtype=np.uint8)
        out[:, :, :3] = rgb_2x
        out[:, :, 3] = alpha_2x

        if not fully_opaque and const_rgb is None:
            # Bleed clean RGB into alpha==0 pixels so bilinear/mipmap filtering never picks up fringe
            zero_a = alpha_2x == 0
            if zero_a.any() and (~zero_a).any():
                bled_out = bleeder.bleed_rgba(out, max_passes=2 if pre_bled else 6)
                out[zero_a, :3] = bled_out[zero_a, :3]
        return out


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
            x = int(kv["x"])
            y = int(kv["y"])
            w = int(kv["width"])
            h = int(kv["height"])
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
    for attempt in range(12):
        try:
            os.replace(tmp_path, dst_path)
            return
        except PermissionError:
            if attempt == 11:
                raise
            time.sleep(0.05 * (attempt + 1))


def write_pack_metadata(dst_root: pathlib.Path, mode: str) -> None:
    model_desc = (
        "2x-StarSample-V2-HQ (HAT Transformer) across all vector/UI/font/BG textures"
        if mode == "hq"
        else "2x-StarSample-V2-HQ (HAT Transformer) for all icons and 2x-StarSample-V2 (ESRGAN) for UI/menus/fonts/BGs"
    )
    pack_json = {
        "textureldr": "1.12.0",
        "name": "Vanilla Extra High (8x)",
        "id": "snix.vanilla_extra_high",
        "version": "2.0.0",
        "author": "Snix",
        "description": (
            f"8x (-xuhd) vanilla Geometry Dash textures generated with {model_desc}, "
            "separate AI alpha upscaling, zero-chroma grayscale locking, and vanilla-matched 2 px gutter extrusion."
        ),
    }
    (dst_root / "pack.json").write_text(json.dumps(pack_json, indent=4) + "\n", encoding="utf-8")
    for stale in ("GJ_GameSheetIcons-xuhd.png", "GJ_GameSheetIcons-xuhd.plist"):
        sp = dst_root / stale
        if sp.exists():
            sp.unlink()

    gk_icon = dst_root / "gk-icon-xuhd.png"
    if gk_icon.exists():
        with Image.open(gk_icon) as im:
            im.convert("RGBA").resize((256, 256), Image.Resampling.LANCZOS).save(dst_root / "pack.png")


# ---------------------------------------------------------------------------
# Sprite-sheet frame extraction, packing, and vanilla-matched gutter extrusion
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
    x, y, w, h = rect
    xs = np.arange(x - dist, x + w + dist)
    ys = np.arange(y - dist + 1, y + h + dist - 1)
    rx = np.concatenate([xs, xs, np.full(ys.size, x - dist), np.full(ys.size, x + w + dist - 1)])
    ry = np.concatenate([np.full(xs.size, y - dist), np.full(xs.size, y + h + dist - 1), ys, ys])
    keep = (rx >= 0) & (rx < sheet_w) & (ry >= 0) & (ry < sheet_h)
    rx, ry = rx[keep], ry[keep]
    return ry, rx, np.clip(ry, y, y + h - 1), np.clip(rx, x, x + w - 1)


def _on_sheet_rects(frames: list[PlistFrame], sheet_w: int, sheet_h: int) -> list[tuple[int, int, int, int]]:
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
    sh, sw, _ = src_rgba.shape
    rects = _on_sheet_rects(frames, sw, sh)
    inside = _frame_mask(rects, sw, sh)
    alpha = src_rgba[:, :, 3]
    out: list[tuple[int, int, int, int]] = []
    for rect in rects:
        ry, rx, ey, ex = _frame_ring(rect, 1, sw, sh)
        gutter = ~inside[ry, rx]
        edge_visible = (alpha[ey, ex] > 0) & gutter
        solid = edge_visible & (alpha[ey, ex] >= 64)
        judged = solid if solid.any() else edge_visible
        total = int(np.count_nonzero(judged))
        if total and int(np.count_nonzero(judged & (alpha[ry, rx] > 0))) * 2 > total:
            out.append(rect)
    return out


def extrude_frame_gutters(canvas: np.ndarray, src_rgba: np.ndarray, frames: list[PlistFrame]) -> int:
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


def upscale_glow_lanczos_2x(bleeder: FastBleedLib, upright: np.ndarray) -> np.ndarray:
    h, w, _ = upright.shape
    alpha = upright[:, :, 3]
    if int(alpha.max()) == 0:
        return np.zeros((h * 2, w * 2, 4), dtype=np.uint8)
    bled = bleeder.bleed_rgba(upright, max_passes=6)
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
    out[a_2x <= 1] = 0
    return out


# ---------------------------------------------------------------------------
# Category Processors
# ---------------------------------------------------------------------------
def process_sprite_sheets(
    label: str,
    jobs: list[TextureJob],
    variant: str,
    is_icon_group: bool,
    engine: StarSampleEngine,
    bleeder: FastBleedLib,
    save_pool: ThreadPoolExecutor,
    compress_level: int,
) -> tuple[int, list[str]]:
    """
    Processes icon sheets or UI/gameplay sheets sprite-by-sprite via StarSample V2.0,
    preserving exact 2x atlas slots, rotation, Lanczos icon glows, and 2 px gutter extrusion.
    """
    engine.load(variant)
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
                errors.append(f"{label} save failed ({base_rel}): {e}")

    ordered = jobs if is_icon_group else sorted(jobs, key=lambda j: -j.pixels)
    log_every = 40 if is_icon_group else 1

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

            ai_count = 0
            for rk, fr_list in frames_by_key.items():
                upright = _extract_upright_frame(rgba, fr_list[0])
                if is_icon_group and all(is_icon_glow_frame(f.name) for f in fr_list):
                    up_arr = upscale_glow_lanczos_2x(bleeder, upright)
                else:
                    up_arr = engine.upscale_rgba_2x(upright, bleeder, wrap_x=False)
                    ai_count += 1
                for fr in fr_list:
                    _paste_frame_2x(canvas, up_arr, fr)

            extrude_frame_gutters(canvas, rgba, frames)
            pending_saves.append((job.base_rel, save_pool.submit(save_png, canvas, job.dst_png, compress_level)))
            drain_saves(12 if is_icon_group else 4)

            if idx % log_every == 0 or idx == len(ordered):
                elapsed = time.perf_counter() - t0
                rate = idx / max(elapsed, 1e-6)
                eta = (len(ordered) - idx) / max(rate, 1e-6)
                if is_icon_group:
                    print(
                        f"  [{label}] {idx}/{len(ordered)} ({idx/len(ordered)*100:5.1f}%) "
                        f"| {rate:.2f} sheets/s | elapsed {elapsed:.0f}s | ETA {eta:.0f}s",
                        flush=True,
                    )
                else:
                    print(
                        f"  [{label} {idx}/{len(ordered)}] {job.base_rel} "
                        f"({sw}x{sh} -> {sw*2}x{sh*2}, {ai_count} sprites) in {time.perf_counter()-ts:.1f}s "
                        f"(elapsed {elapsed:.0f}s)",
                        flush=True,
                    )
        except Exception as e:
            errors.append(f"{label} failed ({job.base_rel}): {e}")

    drain_saves(0)
    print(f"  [{label}] Finished {done}/{len(ordered)} in {time.perf_counter()-t0:.1f}s.", flush=True)
    return done, errors


def process_whole_textures(
    label: str,
    jobs: list[TextureJob],
    variant: str,
    engine: StarSampleEngine,
    bleeder: FastBleedLib,
    save_pool: ThreadPoolExecutor,
    compress_level: int,
) -> tuple[int, list[str]]:
    """Processes standalone UI textures, bitmap fonts (glyph-clamped bleed), and wrap-X tiled BGs."""
    engine.load(variant)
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
                errors.append(f"{label} save failed ({base_rel}): {e}")

    ordered = sorted(jobs, key=lambda j: -j.pixels)
    log_every = 10 if len(ordered) > 30 else 5

    for idx, job in enumerate(ordered, 1):
        try:
            with Image.open(job.src_png) as im:
                rgba = np.array(im.convert("RGBA"), dtype=np.uint8, copy=True)
            wrap_x = (job.category == "tiled")
            pre_bled = False
            if job.category == "font" and job.src_fnt is not None and int(rgba[:, :, 3].min()) < 255:
                glyphs = extract_fnt_glyph_rects(job.src_fnt)
                if glyphs:
                    rgba = bleed_clamped_rects(bleeder, rgba, glyphs, passes=4)
                    pre_bled = True
            up = engine.upscale_rgba_2x(rgba, bleeder, wrap_x=wrap_x, pre_bled=pre_bled)
            pending_saves.append((job.base_rel, save_pool.submit(save_png, up, job.dst_png, compress_level)))
            drain_saves(8)

            if idx % log_every == 0 or idx == len(ordered):
                elapsed = time.perf_counter() - t0
                rate = idx / max(elapsed, 1e-6)
                eta = (len(ordered) - idx) / max(rate, 1e-6)
                print(
                    f"  [{label}] {idx}/{len(ordered)} ({idx/len(ordered)*100:5.1f}%) "
                    f"| elapsed {elapsed:.0f}s | ETA {eta:.0f}s | last={job.base_rel}",
                    flush=True,
                )
        except Exception as e:
            errors.append(f"{label} failed ({job.base_rel}): {e}")

    drain_saves(0)
    print(f"  [{label}] Finished {done}/{len(ordered)} in {time.perf_counter()-t0:.1f}s.", flush=True)
    return done, errors


def process_fast_jobs(
    jobs: list[TextureJob],
    bleeder: FastBleedLib,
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
                    bled = bleed_clamped_rects(bleeder, rgba, rects, passes=4)
                else:
                    bled = bleeder.bleed_rgba(rgba, max_passes=6)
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
        description="Upscale Geometry Dash textures to 8x (-xuhd) using StarSample V2.0 (HAT HQ / ESRGAN)."
    )
    parser.add_argument("--src", type=pathlib.Path, default=DEFAULT_GD_RESOURCES)
    parser.add_argument("--dst", type=pathlib.Path, default=DEFAULT_OUTPUT_PACK)
    parser.add_argument(
        "--mode",
        choices=("balanced", "hq", "fast"),
        default="balanced",
        help=(
            "balanced (default): 2x-StarSample-V2-HQ (HAT bf16) for all icons + 2x-StarSample-V2 (ESRGAN fp16) "
            "for UI/sheets/fonts/BGs (~15 min). "
            "hq: 2x-StarSample-V2-HQ (HAT bf16) for everything (~90 min). "
            "fast: 2x-StarSample-V2 (ESRGAN fp16) for everything (~10 min)."
        ),
    )
    parser.add_argument(
        "--categories",
        type=str,
        default="",
        help="Optional comma-separated subset of categories to run (pixel,glow,icon_sheet,ui_sheet,ui_standalone,font,tiled).",
    )
    parser.add_argument("--workers", type=int, default=min(12, os.cpu_count() or 8))
    parser.add_argument("--compress-level", type=int, default=4)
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
        with ThreadPoolExecutor(max_workers=min(6, args.workers)) as save_pool:
            patched, unchanged, errors = patch_existing_gutters(
                sheets, save_pool, args.compress_level, args.backup_dir
            )
        print(
            f"[ExtraHigh StarSample V2] Gutters: {patched} sheets patched, {unchanged} unchanged, "
            f"{len(errors)} errors in {time.perf_counter() - t_start:.1f}s"
        )
        for e in errors[:25]:
            print("  ERROR:", e)
        return 1 if errors else 0

    bleeder = FastBleedLib()
    jobs, fnt_jobs = discover_assets(args.src, args.dst)

    counts: dict[str, int] = {}
    for j in jobs:
        counts[j.category] = counts.get(j.category, 0) + 1
    total_mp = sum(j.pixels for j in jobs) / 1e6
    print(
        f"[ExtraHigh StarSample V2 ({args.mode})] Discovered {len(jobs)} textures ({total_mp:.1f} input MP), "
        f"{sum(1 for j in jobs if j.src_plist)} plists, {len(fnt_jobs)} fonts."
    )
    print(f"[ExtraHigh StarSample V2 ({args.mode})] Categories: {counts}", flush=True)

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
    print(f"[ExtraHigh StarSample V2] Wrote {plist_done} -xuhd.plist and {fnt_done} -xuhd.fnt descriptors.", flush=True)

    if args.categories.strip():
        allowed = {c.strip() for c in args.categories.split(",") if c.strip()}
        jobs = [j for j in jobs if j.category in allowed]
        print(f"[ExtraHigh StarSample V2] Filtered to categories {sorted(allowed)}: {len(jobs)} textures.")

    if args.skip_existing:
        before = len(jobs)
        jobs = [j for j in jobs if not j.dst_png.exists()]
        print(f"[ExtraHigh StarSample V2] --skip-existing: {before - len(jobs)} skipped, {len(jobs)} remaining.")

    by_cat: dict[str, list[TextureJob]] = {}
    for j in jobs:
        by_cat.setdefault(j.category, []).append(j)

    icon_variant = "v2" if args.mode == "fast" else "hq"
    bulk_variant = "hq" if args.mode == "hq" else "v2"

    engine = StarSampleEngine()
    total_done = 0
    try:
        with ThreadPoolExecutor(max_workers=min(10, args.workers)) as save_pool:
            # A. Pixel art + Soft glow/fire (fast CPU)
            fast_jobs = by_cat.get("pixel", []) + by_cat.get("glow", [])
            if fast_jobs:
                n, errs = process_fast_jobs(fast_jobs, bleeder, save_pool, args.compress_level)
                total_done += n
                all_errors.extend(errs)

            # B. Icons (2x-StarSample-V2-HQ HAT bf16 by default)
            if by_cat.get("icon_sheet"):
                n, errs = process_sprite_sheets(
                    "Icons", by_cat["icon_sheet"], icon_variant, True,
                    engine, bleeder, save_pool, args.compress_level,
                )
                total_done += n
                all_errors.extend(errs)

            # C. Menus / UI / GameSheets (sprite-by-sprite + 2 px gutter extrusion)
            if by_cat.get("ui_sheet"):
                n, errs = process_sprite_sheets(
                    "UI Sheet", by_cat["ui_sheet"], bulk_variant, False,
                    engine, bleeder, save_pool, args.compress_level,
                )
                total_done += n
                all_errors.extend(errs)

            # D. Standalone UI PNGs
            if by_cat.get("ui_standalone"):
                n, errs = process_whole_textures(
                    "UI Standalone", by_cat["ui_standalone"], bulk_variant,
                    engine, bleeder, save_pool, args.compress_level,
                )
                total_done += n
                all_errors.extend(errs)

            # E. Bitmap Fonts (glyph-clamped RGB bleed)
            if by_cat.get("font"):
                n, errs = process_whole_textures(
                    "Fonts", by_cat["font"], bulk_variant,
                    engine, bleeder, save_pool, args.compress_level,
                )
                total_done += n
                all_errors.extend(errs)

            # F. Seamless Tiled Backgrounds / Grounds (wrap-X)
            if by_cat.get("tiled"):
                n, errs = process_whole_textures(
                    "Tiled BGs", by_cat["tiled"], bulk_variant,
                    engine, bleeder, save_pool, args.compress_level,
                )
                total_done += n
                all_errors.extend(errs)
    finally:
        engine.unload()

    write_pack_metadata(args.dst, args.mode)

    elapsed = time.perf_counter() - t_start
    print(
        f"[ExtraHigh StarSample V2 ({args.mode})] COMPLETE in {elapsed:.1f}s: "
        f"textures={total_done}, plists={plist_done}, fonts={fnt_done}, "
        f"gpu_passes={engine.gpu_passes}, const_skipped={engine.skipped_const_passes}, "
        f"errors={len(all_errors)}",
        flush=True,
    )
    if all_errors:
        for e in all_errors[:25]:
            print("  ERROR:", e)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
