<div align="center">

# Extra High Quality

**An 8x texture quality tier for Geometry Dash, one step above High.**

[![Geometry Dash 2.2091](https://img.shields.io/badge/Geometry%20Dash-2.2091-1f6feb)](https://store.steampowered.com/app/322170/Geometry_Dash/)
[![Geode 6.1.0](https://img.shields.io/badge/Geode-6.1.0-8957e5)](https://geode-sdk.org/)
![Windows x64](https://img.shields.io/badge/Windows-x64-57606a)
[![Release](https://img.shields.io/github/v/release/EspenJD/GDxHigh?label=release&color=2ea043)](https://github.com/EspenJD/GDxHigh/releases/latest)
[![Downloads](https://img.shields.io/github/downloads/EspenJD/GDxHigh/total?label=downloads&color=2ea043)](https://github.com/EspenJD/GDxHigh/releases)

[Install](#install) · [Comparisons](#comparisons) · [Pack Creation](#creating--xuhd-texture-packs) · [API](#public-mod-api) · [Building](#building)

</div>

Extra High Quality (`snix.extra_high_quality`) is a [Geode](https://geode-sdk.org/) mod that adds **Extra High** (8x, `-xuhd`) to GD's texture quality options, above **High** (4x, `-uhd`). It can download a complete 8x version of the vanilla textures for you, and anything without an 8x version falls back to High.

## Comparisons

High is on the left, Extra High on the right.

<p align="center">
  <img src="docs/images/compare-menu.png" alt="Hard Demon difficulty face at High (4x), left, and Extra High (8x), right, with a zoomed-in view of the eye and teeth below">
  <br>
  <sub><b>Menu icons:</b> the Hard Demon face at full 8x size, with a 2x zoom below. Made from the texture files, not a screenshot.</sub>
</p>

The next three are in-game screenshots at native resolution.

<p align="center">
  <img src="docs/images/compare-spikes.png" alt="Spike outline at High (4x), left, and Extra High (8x), right">
  <br>
  <sub><b>Spikes:</b> the soft edge along the white outline becomes a clean diagonal.</sub>
</p>

<p align="center">
  <img src="docs/images/compare-sawblade.png" alt="Sawblade at High (4x), left, and Extra High (8x), right">
  <br>
  <sub><b>Sawblade:</b> sharper teeth and a crisper inner ring. The blade spins, so the two shots differ in rotation.</sub>
</p>

<p align="center">
  <img src="docs/images/compare-ship.png" alt="Ship at High (4x), left, and Extra High (8x), right">
  <br>
  <sub><b>Ship:</b> tighter outlines and cleaner corners. The cube was edited out because it used High textures in both shots.</sub>
</p>

## Install

1. Download `snix.extra_high_quality.geode` from the [latest release](https://github.com/EspenJD/GDxHigh/releases/latest) and put it in `geode/mods/` inside your Geometry Dash folder.
2. In the game, open **Options → Graphics → Texture Quality**, go past **High** to **Extra High**, and click **Apply**.
3. If no `-xuhd` texture pack is active yet, the mod asks how you want to get the 8x textures:

| | Automatic | Manual |
| --- | --- | --- |
| **How** | Click **Download Automatically**. | Click **Manual (GitHub)**, or open the [latest release](https://github.com/EspenJD/GDxHigh/releases/latest) yourself. |
| **What happens** | The mod downloads the pack, checks its SHA-256 checksum, extracts it, turns it on, and reloads your textures. | Put `Vanilla-Extra-High-8x.zip` in `geode/config/geode.texture-loader/packs/` and enable it in Texture Loader. |
| **Needs Texture Loader** | No. Without it, the pack goes in the mod's save folder. | Yes |

The pack is about 753 MB. **Skip** turns on Extra High without downloading anything, and missing textures stay at High. You can start the download later from the mod's settings in Geode.

> [!NOTE]
> Uninstalling is safe. GD's own quality setting stays on High (`m_texQuality` = `3`) and the Extra High toggle is stored in Geode's mod save data, so removing the mod puts you back on High without touching `CCGameManager.dat`.

## Highlights

- **8x textures without broken layouts.** GD's global scale factor stays at High. Only `-xuhd` textures get a 2x density multiplier, so UI, other mods, and vanilla sheets keep their sizes.
- **Fast loading.** Up to 6 threads decode textures while GD is still creating its window, using a PNG decoder built on `libdeflate` and SSE2.
- **No shimmering at lower resolutions.** One extra mipmap level with trilinear and anisotropic filtering keeps 8x textures smooth at 720p, 1080p, and 1440p.
- **Texture pack stacking.** Texture Loader's pack order is respected, including partial sheets. A lower-priority 8x pack never overrides a higher-priority pack.
- **GPU and crash protection.** Sheets larger than your GPU's `GL_MAX_TEXTURE_SIZE` fall back to High instead of turning black. If the game crashes while loading Extra High textures, Extra High is turned off for the next launch.
- **Lower memory use.** The mod frees textures that GD leaves behind after a reload, which would otherwise cost over 5 GB of VRAM after the first switch between High and Extra High.

## Mod Compatibility

These mods are optional. The mod looks for them at runtime, so none of them is listed as a dependency in `mod.json`.

| Mod | What Extra High does |
| --- | --- |
| Texture Loader (`geode.texture-loader`) | Follows its pack order and partial-sheet stacking (see [Creating `-xuhd` Texture Packs](#creating--xuhd-texture-packs)). |
| Geode's own UI text (`geode::BitmapFont`) | Loads `-xuhd` fonts and scales their metrics by `0.5x`. |
| Async Load API (`dankmeme.async-load-api`, used by Globed's icon preloader) | Redirects `-uhd` images and sheets to `-xuhd` and scales the parsed frames by `0.5x`. `-xuhd.plist` files are recognized by their contents, so hand-made sheets work even if their metadata does not name the `-xuhd` texture. |
| More Icons (`hiimjustin000.more_icons`) | Stops `-xuhd` files from being listed as extra icons, and upgrades the vanilla icon paths it returns. |

> [!NOTE]
> **Globed VRAM usage:** Using **Globed** together with **Extra High** can use a substantial amount of VRAM (~6 GB total, vs. ~2.2–2.5 GB without Globed preloading) because Globed preloads every vanilla icon and death effect at 8x on startup. If you are short on VRAM, enable **Defer Preloading** in Globed's settings.

The Async Load API support is all-or-nothing. If one of its hooks cannot be installed, the mod logs a warning and everything loaded through that API stays at High.

To see what gets loaded, turn on **Log -xuhd Asset Resolution** (`log-xuhd-loads`) in the mod settings. It writes `-xuhd` lookups, fallbacks, texture tags, and GPU size-guard messages to the Geode log.

## How It Works

Each `-xuhd` texture is drawn at twice the density of High, while everything else in the game keeps its normal scale.

<details>
<summary><b>Scaling, fallback, and safety guards</b></summary>

Instead of changing `CCDirector::m_fContentScaleFactor` globally (which would break vanilla `-uhd` sheets, third-party Geode mods, UI layouts, and `CCRenderTexture`s), Extra High keeps GD's base scale factor at **High (`4.0f`)** and tracks a per-texture density multiplier (`2.0f`) for every `-xuhd` texture loaded via sync, async, or live-reload paths.

- **`-xuhd` assets** render at true 8x pixel density while preserving exact vanilla point sizes, UV tiling, `CCSpriteBatchNode`, `CCScale9Sprite`, BMFonts (`CCLabelBMFont` and `MultilineBitmapFont`/`TextArea`), and particle systems.
- **Missing `-xuhd` assets** automatically fall back cleanly per search path (`-xuhd` -> `-uhd` -> `-hd` -> SD).
- **GPU `GL_MAX_TEXTURE_SIZE` safety guard** probes `-xuhd` image dimensions before GPU upload; oversized or unreadable sheets log a warning and fall back cleanly to `-uhd` (along with any paired `-xuhd.plist`/`.fnt`) instead of turning black.
- **Crash-loop guard** detects crashes occurring during asset loading/reloading in Extra High mode and automatically disables Extra High on the next launch to prevent boot loops.

</details>

<details>
<summary><b>Loading speed and memory</b></summary>

An `-xuhd` sheet has four times as many pixels as its `-uhd` version. These parts keep loading times close to High without lowering the quality.

- **Decoding ahead** (`src/image/TexturePredecoder`): while GD is still creating its window, up to 6 threads decode the textures the loading screen is about to ask for. The list is only a guess. Path resolution still decides what is loaded, and anything that was not prepared is decoded on the spot. All leftover buffers are freed when the main menu opens. They never use more than 1.5 GB or a quarter of the free memory.
- **Fast PNG decoder** (`src/image/FastPng`): handles 8-bit RGBA, non-interlaced PNGs with [libdeflate](https://github.com/ebiggers/libdeflate) and SSE2. It leaves every other file to the regular loader (including mods that replace it, such as ImagePlus). The pixels are identical to what ImagePlus produces; Cocos' own loader rounds semi-transparent colors up by at most 1/255. Save `-xuhd` textures in that format to benefit from it.
- **Mipmaps without waiting** (`src/image/XuhdMipmaps`): both mip levels are allocated before the pixels are uploaded, and OpenGL is never asked for its state in between, because that makes the driver finish all queued uploads first. Textures made by Async Load API get room for the second level when they are created, so they do not have to be copied afterwards.
- **No leftovers after a reload:** GD never frees the textures it loaded while starting, which would cost over 5 GB of VRAM after the first switch between High and Extra High. The mod frees them when GD drops its texture cache.
- **No duplicate textures:** GD forgets the textures of icons and death effects it no longer needs, but keeps their sprite frames, so the memory stays in use and the next load creates the texture again. The mod reuses icon textures instead, and frees the previous death effect when another one is loaded. With Globed installed, death effects stay loaded and are reused. A texture is also loaded only once if mods write its path with different slashes.

</details>

## Creating `-xuhd` Texture Packs

Add `-xuhd` files to any Texture Loader pack. A PNG at twice the `-uhd` size is enough; matching `.plist` and `.fnt` files are optional.

<details>
<summary><b>File formats, sheets and fonts, pack priority, gutters, and limitations</b></summary>

Place `-xuhd` files in any `geode.texture-loader` texture pack (or in `Resources/`).

- **Image formats on Windows:** Cocos2d-x decodes `.png`, `.jpg`/`.jpeg`, and TIFF natively (PNG is recommended, and `CCTextureCache::reloadTexture` live-reload targets PNG). The GPU dimension guard also probes `.webp` headers for mods that add WebP decoding.
- **Descriptor formats:** `.plist` spritesheets and `.fnt` bitmap fonts.

### 1. Full `-xuhd` Spritesheet / Font Pairs
Provide both the 8x image and its matching 8x metadata:
- `GJ_GameSheet-xuhd.png` + `GJ_GameSheet-xuhd.plist`
- `bigFont-xuhd.png` + `bigFont-xuhd.fnt`

Parsed sprite frame coordinates and BMFont / `FontObject` glyph & kerning metrics are automatically scaled by `0.5x` relative to the `4.0f` base coordinate space.
- **BMFont tip:** Prefer **even** integer pixel metrics (`x`, `y`, `width`, `height`, `xoffset`, `yoffset`, `xadvance`, `lineHeight`, `padding`, kerning) in `-xuhd.fnt` files so halving to 4x integer fields stays exact without 1px rounding.
- **Atomic pairing:** Orphan or mismatched `-xuhd.plist` / `-xuhd.fnt` files whose referenced texture is missing, resolves to a non-`-xuhd` texture, or exceeds `GL_MAX_TEXTURE_SIZE` log a warning and fall back cleanly to `-uhd`.

### 2. PNG-Only 2x Upscales (No `.plist` or `.fnt` Edits Required)
Provide only a 2x-upscaled image (`2x` the dimensions of the `-uhd` image):
- `GJ_GameSheet-xuhd.png` (pairs automatically with existing `GJ_GameSheet-uhd.plist`)
- `bigFont-xuhd.png` (pairs automatically with existing `bigFont-uhd.fnt`)
- Standalone images such as `game_bg_01_001-xuhd.png`, `groundSquare_01_001-xuhd.png`, or `square02_001-xuhd.png`

Because the `-uhd.plist` / `-uhd.fnt` metrics remain in `4x` space, the per-texture `2.0x` UV scaling automatically samples the exact 2x-upscaled regions.

### Texture Loader Priority & Partial-Sheet Stacking
Search-path order in `CCFileUtils::m_searchPathArray` is strictly respected:
- Within each pack/folder, `-xuhd` -> `-uhd` -> `-hd` -> SD is checked before descending to lower-priority packs.
- A higher-priority Texture Loader pack providing `-uhd`, `-hd`, or SD is **never** shadowed by a lower-priority pack's `-xuhd`.
- Partial `-xuhd.plist` sheets stack cleanly with lower-priority packs and vanilla `-uhd.plist` sheets (with lazy texture uploading for fully shadowed sheets and format-3 alias preservation).
- **`-hd` / SD fallbacks:** Assets that fall back to `-hd` or SD (such as vanilla `game_bg_*-hd.png` backgrounds) retain vanilla High's native `4x` behavior and scaling — Extra High only applies its `2.0x` density multiplier to `-xuhd` textures.

### Atlas Gutters & Mipmaps
With **Trilinear Mipmaps & Anisotropic Filtering** (`xuhd-mipmaps`, on by default) the mod adds mip level 1 to every `-xuhd` texture. That level has the same resolution as the `-uhd` texture, so 8x assets do not shimmer when they are drawn smaller than their full size. Reload textures after changing the setting.

- **Repeat frame edges 2 px into the gutter** for frames that have to tile or touch without a seam, such as blocks. Vanilla `-uhd` sheets do this with 1 px. Without it, solid edges blend with the transparent gutter and turn partly see-through.
- Leave at least 4 px between such frames, so that their borders do not overlap.
- The mod stops at level 1 because a 2 px border is only half a texel wide at level 2.

### Known Raw-Pixel Consumer Limitations
Direct raw-pixel consumers that bypass `CCSprite` UV scaling or compute layout directly from `CCTexture2D::getContentSizeInPixels()` / `getPixelsWide()` (such as `CCLabelAtlas`) see true 8x pixel dimensions. Mods drawing custom geometry against `-xuhd` textures can query `extra_high::getTextureScaleMultiplier(tex)` to account for the 2x density.

</details>

## Public Mod API

Other Geode mods can depend on `snix.extra_high_quality` optionally using Geode's event-export API (no hard linking required). `snix.extra_high_quality` uses `"early-load": true`, so its exports are registered before standard mods load; for best portability with optional dependencies, call API functions after `ModsLoaded` (e.g., from `$on_game(Loaded)` or later).

<details>
<summary><b>Setup and code example</b></summary>

Add to `mod.json`:
```json
"dependencies": {
    "snix.extra_high_quality": {
        "version": ">=1.0.0",
        "required": false
    }
}
```

Include the API header:
```cpp
#include <asp/fs/std.hpp>
#include <snix.extra_high_quality/ExtraHigh.hpp>

// Query Extra High state
bool enabled = extra_high::isExtraHighEnabled().unwrapOr(false);
float scale = extra_high::getEffectiveScaleFactor().unwrapOr(
    cocos2d::CCDirector::get()->getContentScaleFactor()
);
std::string suffix = extra_high::getQualitySuffix().unwrapOr("-uhd");
int maxTexSize = extra_high::getMaxSupportedTextureSize().unwrapOr(0);

// Query or manually tag a custom 8x texture
float mult = extra_high::getTextureScaleMultiplier(myTexture).unwrapOr(1.0f);
(void)extra_high::setTextureScaleMultiplier(myTexture, 2.0f);

// Register/unregister a mod directory containing -xuhd assets
if (auto xuhdDir = (Mod::get()->getResourcesDir() / "xuhd").toStdPath()) {
    (void)extra_high::registerExtraHighSearchPath(*xuhdDir);
    (void)extra_high::unregisterExtraHighSearchPath(*xuhdDir);
}

// Listen for Extra High state changes (store the returned ListenerHandle or call .leak())
extra_high::ExtraHighChangedEvent().listen([](bool isNowEnabled) {
    geode::log::info("Extra High is now {}", isNowEnabled ? "ON" : "OFF");
}).leak();
```

</details>

## Generating the Vanilla 8x Pack

`tools/upscale_to_xuhd.py` upscales the vanilla `-uhd` textures to a `-xuhd` Texture Loader pack using the **[StarSample V2.0](https://github.com/Derpiesaurus/models)** vector-cartoon super-resolution models (`2x-StarSample-V2-HQ` HAT Transformer for all icons and `2x-StarSample-V2` ESRGAN for UI/sheets/fonts/backgrounds by default), with separate AI alpha upscaling, automatic grayscale chroma locking (zero colored pixels on monochrome black outlines), seamless wrap-X tiling for backgrounds, Lanczos 2× for soft glows/fire, and exact 2× nearest-neighbor for pixel art.

<details>
<summary><b>Requirements, commands, and options</b></summary>

It needs Python 3 with PyTorch (CUDA recommended), `spandrel`, `numpy`, and `Pillow`. The command below assumes they are installed in a virtual environment at `tools/.venv/`, which is not part of the repository. Model weights are cached in `tools/weights/` and auto-downloaded on first run if missing. Optional `tools/bin/tm2_finish.dll` accelerates transparent-pixel RGB bleeding (falls back to NumPy automatically). Its source and build command are in [`tools/tm2_finish.cpp`](tools/tm2_finish.cpp).

Run:

```cmd
tools\.venv\Scripts\python.exe tools/upscale_to_xuhd.py
```

| Option | Meaning |
| --- | --- |
| `--mode balanced\|hq\|fast` | `balanced` (default): `2x-StarSample-V2-HQ` (HAT bf16) for all icons + `2x-StarSample-V2` (ESRGAN fp16) for UI/sheets/fonts/BGs. `hq`: HAT everywhere. `fast`: ESRGAN everywhere. |
| `--categories <list>` | Run only selected categories (`pixel,glow,icon_sheet,ui_sheet,ui_standalone,font,tiled`). |
| `--src`, `--dst` | Game `Resources` folder and output pack. The defaults point to the standard Steam install. |
| `--skip-existing` | Only generate textures that are missing from the pack. |
| `--patch-gutters` | Only add the 2 px edge borders to sheets that are already in the pack, without upscaling again. Safe to run more than once. |
| `--backup-dir <folder>` | With `--patch-gutters`: keep a copy of every sheet that gets changed. |

Sheets are re-packed at exactly twice their size. Frames whose edges the `-uhd` sheet repeats in the gutter get the same treatment at 2 px; other frames keep an empty gutter, as in vanilla.

</details>

<details>
<summary><b>Packaging a GitHub release</b></summary>

To bundle `Vanilla-Extra-High-8x.zip`, its `.sha256` checksum (verified automatically by the in-mod downloader), and `snix.extra_high_quality.geode` into `dist/`:

```cmd
python tools/package_release_pack.py
```

Pass `--optimize` to run a lossless `oxipng` pass on a temporary copy before zipping. Upload all three files from `dist/` to a GitHub Release so both automatic in-mod downloads and manual downloads work immediately.

</details>

## Building

Requires CMake, Visual Studio 2022 Build Tools (`vcvars64`), LLVM `clang-cl` + `lld-link`, Ninja, Geode CLI `>=4.0.1`, and `GEODE_SDK` pointing to Geode SDK `6.1.0`.

<details>
<summary><b>Build commands</b></summary>

```cmd
"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
set "PATH=C:\Program Files\LLVM\bin;%PATH%"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_LINKER=lld-link
cmake --build build
```

CMake downloads [libdeflate](https://github.com/ebiggers/libdeflate) (MIT license) and links it statically, so players do not need anything extra.

</details>

## License

The mod's code is available under the [MIT License](LICENSE). This does not cover Geometry Dash artwork, including the upscaled textures in the 8x pack, which belongs to RobTop Games.
