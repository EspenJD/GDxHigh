#pragma once

#include <Geode/Geode.hpp>

// Mip level 1 with trilinear + anisotropic filtering for -xuhd textures. Main thread only.
//
// The driver runs OpenGL calls on a thread of its own, so every glGet* / glGetError call makes the main
// thread wait for all uploads queued so far. The two fast paths below therefore never ask it anything.
// They also create both levels before any pixels arrive: adding a level to an existing texture makes the
// driver reallocate and copy all of it, which costs several times more than the upload itself.
namespace xuhd_mipmaps {
    // Only build mip level 1, which has the same resolution as the -uhd texture.
    // Sheets that repeat frame edges into the gutter do so for 2 px at 8x. That is one full
    // texel at level 1, so a bilinear sample inside such a frame never reaches past the repeated
    // edge. At level 2 it is only half a texel and edges would bleed.
    // Whether a texture is an atlas is not known here, so standalone textures get the same cap.
    inline constexpr GLint kMaxLevel = 1;

    // Whether a texture of this size gets a mipmap at all (enabled, supported, and large enough).
    bool isWanted(unsigned int width, unsigned int height);

    // Fast path for textures loaded by Cocos: uploads `pixels` (RGBA8) into a texture that
    // CCTexture2D::initWithData has just created without data.
    void upload(cocos2d::CCTexture2D* texture, void const* pixels);

    // Adds the mipmap to a texture that already has its pixels. Uses the fast path if the texture was
    // created by Async Load API with room for it, otherwise promotes or extends it (slow).
    void addTo(cocos2d::CCTexture2D* texture);

    // Lets Async Load API create its textures with room for the mipmap. Only has an effect if called
    // after OpenGL was initialized and before Async Load API sets itself up in LoadingLayer::init.
    // `addressInAsyncLoad` is any function in its DLL.
    void installAsyncLoadHook(void* addressInAsyncLoad);

    // Forgets textures that Async Load API created but that were never passed to `addTo`.
    void clearAsyncLoadTextures();
}
