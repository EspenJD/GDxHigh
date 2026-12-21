# Extra High Quality (`snix.extra_high_quality`)

A Geometry Dash Geode mod that adds an **Extra High** (`8x`, `-xuhd`) texture quality tier above **High** (`4x`, `-uhd`) with automatic fallback to High, full `geode.texture-loader` partial-sheet stacking support, GPU texture-size protection, crash-loop recovery, and an optional-dependency public mod API.

## How It Works

Instead of changing `CCDirector::m_fContentScaleFactor` globally (which would break vanilla `-uhd` sheets, third-party Geode mods, UI layouts, and `CCRenderTexture`s), Extra High keeps GD's base scale factor at **High (`4.0f`)** and tracks a per-texture density multiplier (`2.0f`) for every `-xuhd` texture loaded via sync, async, or live-reload paths.

- **`-xuhd` assets** render at true 8x pixel density while preserving exact vanilla point sizes, UV tiling, `CCSpriteBatchNode`, `CCScale9Sprite`, BMFonts (`CCLabelBMFont` and `MultilineBitmapFont`/`TextArea`), and particle systems.
- **Missing `-xuhd` assets** automatically fall back cleanly per search path (`-xuhd` -> `-uhd` -> `-hd` -> SD).
- **GPU `GL_MAX_TEXTURE_SIZE` safety guard** probes `-xuhd` image dimensions before GPU upload; oversized or unreadable sheets log a warning and fall back cleanly to `-uhd` (along with any paired `-xuhd.plist`/`.fnt`) instead of turning black.
- **Crash-loop guard** detects crashes occurring during asset loading/reloading in Extra High mode and automatically disables Extra High on the next launch to prevent boot loops.

## Player Usage

1. Open **Options -> Graphics -> Texture Quality** and cycle past **High** to select **Extra High**.
2. Click **Apply** to reload textures into Extra High mode.
3. **Uninstall-safe:** GD's own `m_texQuality` save value stays on **High (`3`)**, while the Extra High toggle is stored in Geode mod save data. Uninstalling the mod cleanly reverts GD to High without corrupting `CCGameManager.dat`.
4. Enable **Log -xuhd Asset Resolution** (`log-xuhd-loads`) in Geode mod settings to inspect `-xuhd` lookups, fallbacks, texture tags, and GPU size-guard messages in the Geode log.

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

`tools/upscale_to_xuhd.py` upscales the vanilla `-uhd` textures to a `-xuhd` Texture Loader pack, following the upscaling and post-processing steps of Texture-Manager-2 0.5.1. The top of the script describes what happens to each type of texture.

It needs Windows, a Vulkan-capable GPU, and:
- Python 3 with `numpy` and `Pillow`
- `tools/bin/realesrgan/` and `tools/bin/waifu2x/`: the `realesrgan-ncnn-vulkan` and `waifu2x-ncnn-vulkan` releases, including their model folders
- `tools/bin/tm2_finish.dll`, built from `tools/` in the same environment as the mod (see [Building](#building)):

```cmd
clang-cl /std:c++17 /O2 /EHsc /LD tm2_finish.cpp /Fe:bin/tm2_finish.dll
```

Then run:

```cmd
python tools/upscale_to_xuhd.py
```

| Option | Meaning |
| --- | --- |
| `--src`, `--dst` | Game `Resources` folder and output pack. The defaults point to the standard Steam install. |
| `--skip-existing` | Only generate textures that are missing from the pack. |
| `--patch-gutters` | Only add the 2 px edge borders to sheets that are already in the pack, without upscaling again. Safe to run more than once. |
| `--backup-dir <folder>` | With `--patch-gutters`: keep a copy of every sheet that gets changed. |

Sheets are re-packed at exactly twice their size. Frames whose edges the `-uhd` sheet repeats in the gutter get the same treatment at 2 px; other frames keep an empty gutter, as in vanilla.

## Building

Requires CMake, Visual Studio 2022 Build Tools (`vcvars64`), LLVM `clang-cl` + `lld-link`, Ninja, Geode CLI `>=4.0.1`, and `GEODE_SDK` pointing to Geode SDK `6.1.0`.

```cmd
"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
set "PATH=C:\Program Files\LLVM\bin;%PATH%"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_LINKER=lld-link
cmake --build build
```
