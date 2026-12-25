# Extra High Quality (`snix.extra_high_quality`)

A Geometry Dash Geode mod that adds an **Extra High** (`8x`, `-xuhd`) texture quality tier above **High** (`4x`, `-uhd`) with automatic fallback to High, full `geode.texture-loader` partial-sheet stacking support, GPU texture-size protection, crash-loop recovery, and an optional-dependency public mod API.

## How It Works

Instead of changing `CCDirector::m_fContentScaleFactor` globally (which would break vanilla `-uhd` sheets, third-party Geode mods, UI layouts, and `CCRenderTexture`s), Extra High keeps GD's base scale factor at **High (`4.0f`)** and tracks a per-texture density multiplier (`2.0f`) for every `-xuhd` texture loaded via sync, async, or live-reload paths.

- **`-xuhd` assets** render at true 8x pixel density while preserving exact vanilla point sizes, UV tiling, `CCSpriteBatchNode`, `CCScale9Sprite`, BMFonts (`CCLabelBMFont` and `MultilineBitmapFont`/`TextArea`), and particle systems.
- **Missing `-xuhd` assets** automatically fall back cleanly per search path (`-xuhd` -> `-uhd` -> `-hd` -> SD).
- **GPU `GL_MAX_TEXTURE_SIZE` safety guard** probes `-xuhd` image dimensions before GPU upload; oversized or unreadable sheets log a warning and fall back cleanly to `-uhd` (along with any paired `-xuhd.plist`/`.fnt`) instead of turning black.
- **Crash-loop guard** detects crashes occurring during asset loading/reloading in Extra High mode and automatically disables Extra High on the next launch to prevent boot loops.

### Loading Speed

An `-xuhd` sheet has four times as many pixels as its `-uhd` version. These parts keep loading times close to High without lowering the quality.

- **Decoding ahead** (`src/image/TexturePredecoder`): while GD is still creating its window, up to 6 threads decode the textures the loading screen is about to ask for. The list is only a guess. Path resolution still decides what is loaded, and anything that was not prepared is decoded on the spot. All leftover buffers are freed when the main menu opens. They never use more than 1.5 GB or a quarter of the free memory.
- **Fast PNG decoder** (`src/image/FastPng`): handles 8-bit RGBA, non-interlaced PNGs with [libdeflate](https://github.com/ebiggers/libdeflate) and SSE2. It leaves every other file to the regular loader (including mods that replace it, such as ImagePlus). The pixels are identical to what ImagePlus produces; Cocos' own loader rounds semi-transparent colors up by at most 1/255. Save `-xuhd` textures in that format to benefit from it.
- **Mipmaps without waiting** (`src/image/XuhdMipmaps`): both mip levels are allocated before the pixels are uploaded, and OpenGL is never asked for its state in between, because that makes the driver finish all queued uploads first. Textures made by Async Load API get room for the second level when they are created, so they do not have to be copied afterwards.
- **No leftovers after a reload:** GD never frees the textures it loaded while starting, which would cost over 5 GB of VRAM after the first switch between High and Extra High. The mod frees them when GD drops its texture cache.
- **No duplicate textures:** GD forgets the textures of icons and death effects it no longer needs, but keeps their sprite frames, so the memory stays in use and the next load creates the texture again. The mod reuses icon textures instead, and frees the previous death effect when another one is loaded. With Globed installed, death effects stay loaded and are reused. A texture is also loaded only once if mods write its path with different slashes.

## Player Usage

1. Install `snix.extra_high_quality.geode` (and optionally `geode.texture-loader` if you want to stack other texture packs on top).
2. Open **Options -> Graphics -> Texture Quality**, cycle past **High** to select **Extra High**, and click **Apply**.
3. **Getting the 8x Textures:** If no `-xuhd` texture pack is active yet, the mod prompts you with three choices:
   - **Download Automatically:** Streams `Vanilla-Extra-High-8x.zip` directly from [GitHub Releases](https://github.com/EspenJD/GDxHigh/releases/latest) (~550–760 MB) with a live progress bar, verifies its SHA-256 checksum (when present), extracts it safely into your Texture Loader packs folder (or the mod's save folder if Texture Loader isn't installed), activates it automatically, and reloads textures.
   - **Manual (GitHub):** Opens GitHub Releases in your browser so you can download `Vanilla-Extra-High-8x.zip` yourself and drop it into `geode/config/geode.texture-loader/packs/`.
   - **Skip:** Continues enabling Extra High without downloading (falls back to High for missing `-xuhd` assets).
   - You can also trigger **Download** or open **GitHub** at any time from **Geode Mod Settings -> Extra High Quality**.
4. **Uninstall-safe:** GD's own `m_texQuality` save value stays on **High (`3`)**, while the Extra High toggle is stored in Geode mod save data. Uninstalling the mod cleanly reverts GD to High without corrupting `CCGameManager.dat`.
5. Enable **Log -xuhd Asset Resolution** (`log-xuhd-loads`) in Geode mod settings to inspect `-xuhd` lookups, fallbacks, texture tags, and GPU size-guard messages in the Geode log.

## Creating `-xuhd` Texture Packs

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

## Compatibility With Other Mods

These mods are optional. The mod looks for them at runtime, so none of them is listed as a dependency in `mod.json`.

| Mod | What Extra High does |
| --- | --- |
| Texture Loader (`geode.texture-loader`) | Follows its pack order and partial-sheet stacking (see above). |
| Geode's own UI text (`geode::BitmapFont`) | Loads `-xuhd` fonts and scales their metrics by `0.5x`. |
| Async Load API (`dankmeme.async-load-api`, used by Globed's icon preloader) | Redirects `-uhd` images and sheets to `-xuhd` and scales the parsed frames by `0.5x`. `-xuhd.plist` files are recognized by their contents, so hand-made sheets work even if their metadata does not name the `-xuhd` texture. |
| More Icons (`hiimjustin000.more_icons`) | Stops `-xuhd` files from being listed as extra icons, and upgrades the vanilla icon paths it returns. |

The Async Load API support is all-or-nothing. If one of its hooks cannot be installed, the mod logs a warning and everything loaded through that API stays at High.

## Public Mod API

Other Geode mods can depend on `snix.extra_high_quality` optionally using Geode's event-export API (no hard linking required). `snix.extra_high_quality` uses `"early-load": true`, so its exports are registered before standard mods load; for best portability with optional dependencies, call API functions after `ModsLoaded` (e.g., from `$on_game(Loaded)` or later).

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

## Generating the Vanilla 8x Pack

`tools/upscale_to_xuhd.py` upscales the vanilla `-uhd` textures to a `-xuhd` Texture Loader pack using the **StarSample V2.0** vector-cartoon super-resolution models (`2x-StarSample-V2-HQ` HAT Transformer for all icons and `2x-StarSample-V2` ESRGAN for UI/sheets/fonts/backgrounds by default), with separate AI alpha upscaling, automatic grayscale chroma locking (zero colored pixels on monochrome black outlines), seamless wrap-X tiling for backgrounds, Lanczos 2× for soft glows/fire, and exact 2× nearest-neighbor for pixel art.

It needs Python 3 with PyTorch (CUDA recommended), `spandrel`, `numpy`, and `Pillow` (pre-installed in `tools/.venv/`). Model weights are cached in `tools/weights/` and auto-downloaded on first run if missing. Optional `tools/bin/tm2_finish.dll` accelerates transparent-pixel RGB bleeding (falls back to NumPy automatically).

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

### Packaging a GitHub Release
To bundle `Vanilla-Extra-High-8x.zip`, its `.sha256` checksum (verified automatically by the in-mod downloader), and `snix.extra_high_quality.geode` into `dist/`:

```cmd
python tools/package_release_pack.py
```

Pass `--optimize` to run a lossless `oxipng` pass on a temporary copy before zipping. Upload all three files from `dist/` to a GitHub Release so both automatic in-mod downloads and manual downloads work immediately.

## Building

Requires CMake, Visual Studio 2022 Build Tools (`vcvars64`), LLVM `clang-cl` + `lld-link`, Ninja, Geode CLI `>=4.0.1`, and `GEODE_SDK` pointing to Geode SDK `6.1.0`.

```cmd
"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
set "PATH=C:\Program Files\LLVM\bin;%PATH%"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_LINKER=lld-link
cmake --build build
```

CMake downloads [libdeflate](https://github.com/ebiggers/libdeflate) (MIT license) and links it statically, so players do not need anything extra.
