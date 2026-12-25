#include "XuhdMipmaps.hpp"

#include "../ExtraHighManager.hpp"

#include <algorithm>
#include <unordered_set>

#include <Windows.h>
#include <Psapi.h>
#include <intrin.h>

using namespace geode::prelude;

namespace {
    // Missing from the OpenGL headers that come with Cocos.
    constexpr GLenum kRgba8 = 0x8058;
    constexpr GLenum kBaseLevel = 0x813C;
    constexpr GLenum kMaxLevelParam = 0x813D;
    constexpr GLenum kLodBias = 0x8501;
    constexpr GLenum kMaxAnisotropy = 0x84FE;
    constexpr GLenum kMaxSupportedAnisotropy = 0x84FF;
    constexpr GLenum kImmutableFormat = 0x912F;
    constexpr GLenum kImmutableLevels = 0x82DF;

    using GenerateMipmapFn = void (APIENTRY*)(GLenum);
    using TexStorage2DFn = void (APIENTRY*)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    using CopyImageSubDataFn = void (APIENTRY*)(
        GLuint, GLenum, GLint, GLint, GLint, GLint,
        GLuint, GLenum, GLint, GLint, GLint, GLint,
        GLsizei, GLsizei, GLsizei
    );
    // OpenGL 4.5: these take the texture directly instead of using the bound one.
    using GenerateTextureMipmapFn = void (APIENTRY*)(GLuint);
    using TextureParameteriFn = void (APIENTRY*)(GLuint, GLenum, GLint);
    using TextureParameterfFn = void (APIENTRY*)(GLuint, GLenum, GLfloat);

    struct OpenGl {
        GenerateMipmapFn generateMipmap = nullptr;
        TexStorage2DFn texStorage2D = nullptr;
        CopyImageSubDataFn copyImageSubData = nullptr;
        GenerateTextureMipmapFn generateTextureMipmap = nullptr;
        TextureParameteriFn textureParameteri = nullptr;
        TextureParameterfFn textureParameterf = nullptr;
        float maxAnisotropy = 0.0f;

        OpenGl() {
            auto load = [](auto& fn, char const* name) {
                fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(wglGetProcAddress(name));
            };
            load(generateMipmap, "glGenerateMipmap");
            if (!generateMipmap) load(generateMipmap, "glGenerateMipmapEXT");
            load(texStorage2D, "glTexStorage2D");
            load(copyImageSubData, "glCopyImageSubData");
            load(generateTextureMipmap, "glGenerateTextureMipmap");
            load(textureParameteri, "glTextureParameteri");
            load(textureParameterf, "glTextureParameterf");

            clearErrors();
            GLfloat supported = 0.0f;
            glGetFloatv(kMaxSupportedAnisotropy, &supported);
            if (glGetError() == GL_NO_ERROR && supported > 1.0f) {
                maxAnisotropy = std::min(supported, 16.0f);
            }
        }

        bool hasDirectStateAccess() const {
            return generateTextureMipmap && textureParameteri && textureParameterf;
        }

        // So that later error checks only reflect our own calls. Bounded, because glGetError keeps
        // returning an error when there is no usable context.
        static void clearErrors() {
            for (int i = 0; i < 32 && glGetError() != GL_NO_ERROR; ++i) {}
        }
    };

    OpenGl const& gl() {
        static OpenGl const instance; // First used while loading textures, so there is a context.
        return instance;
    }

    void setFilters() {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameterf(GL_TEXTURE_2D, kLodBias, -0.25f);
        if (gl().maxAnisotropy > 1.0f) {
            glTexParameterf(GL_TEXTURE_2D, kMaxAnisotropy, gl().maxAnisotropy);
        }
    }

    // --- Async Load API ------------------------------------------------------------------------------
    // It creates its textures with glTexStorage2D and a single level, which can never be extended.
    // It copies the function pointer from glew32.dll once, in LoadingLayer::init, so replacing the pointer
    // before that makes it call our function instead.

    TexStorage2DFn s_origTexStorage2D = nullptr;
    uintptr_t s_asyncLoadBegin = 0;
    uintptr_t s_asyncLoadEnd = 0;
    std::unordered_set<GLuint> s_asyncLoadTextures; // Created with kMaxLevel + 1 levels

    void APIENTRY hookTexStorage2D(GLenum target, GLsizei levels, GLenum format, GLsizei width, GLsizei height) {
        auto const caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
        auto& mgr = ExtraHighManager::get();
        // The file is not known here. A texture that turns out not to be -xuhd keeps an unused level.
        if (levels == 1 && target == GL_TEXTURE_2D && format == kRgba8 &&
            caller >= s_asyncLoadBegin && caller < s_asyncLoadEnd &&
            mgr.isMainThread() && mgr.isExtraHighActiveForScaling() &&
            width > 0 && height > 0 && xuhd_mipmaps::isWanted(width, height)) {
            // Nothing is queued at this point (glGenTextures came right before), so asking is cheap.
            GLint texture = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
            if (texture != 0) {
                levels = xuhd_mipmaps::kMaxLevel + 1;
                s_asyncLoadTextures.insert(static_cast<GLuint>(texture));
            }
        }
        s_origTexStorage2D(target, levels, format, width, height);
    }

    // --- Generic path --------------------------------------------------------------------------------

    // Promotes a texture with a single immutable level by copying it on the GPU.
    void promoteImmutable(CCTexture2D* texture, GLint previousBinding) {
        auto const& fn = gl();
        auto const width = static_cast<GLsizei>(texture->getPixelsWide());
        auto const height = static_cast<GLsizei>(texture->getPixelsHigh());
        GLuint const oldName = texture->getName();
        auto restoreBinding = [&] { glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousBinding)); };

        if (!fn.texStorage2D || !fn.copyImageSubData ||
            texture->getPixelFormat() != kCCTexture2DPixelFormat_RGBA8888) {
            restoreBinding();
            return;
        }

        GLint wrapS = GL_CLAMP_TO_EDGE;
        GLint wrapT = GL_CLAMP_TO_EDGE;
        glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, &wrapS);
        glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, &wrapT);

        GLuint newName = 0;
        glGenTextures(1, &newName);
        if (newName == 0) {
            restoreBinding();
            return;
        }

        glBindTexture(GL_TEXTURE_2D, newName);
        fn.texStorage2D(GL_TEXTURE_2D, xuhd_mipmaps::kMaxLevel + 1, kRgba8, width, height);
        fn.copyImageSubData(
            oldName, GL_TEXTURE_2D, 0, 0, 0, 0,
            newName, GL_TEXTURE_2D, 0, 0, 0, 0,
            width, height, 1
        );
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrapS);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrapT);
        glTexParameteri(GL_TEXTURE_2D, kBaseLevel, 0);
        glTexParameteri(GL_TEXTURE_2D, kMaxLevelParam, xuhd_mipmaps::kMaxLevel);
        fn.generateMipmap(GL_TEXTURE_2D);

        if (glGetError() == GL_NO_ERROR) {
            setFilters();
            (void)glGetError();
            texture->m_uName = newName;
            texture->m_bHasMipmaps = true;
            restoreBinding();
            // Also drops the name from Cocos's bind cache, so a reused name is bound again.
            cocos2d::ccGLDeleteTexture(oldName);
        } else {
            restoreBinding();
            cocos2d::ccGLDeleteTexture(newName);
        }
    }
}

namespace xuhd_mipmaps {
    bool isWanted(unsigned int width, unsigned int height) {
        return std::min(width, height) >= 8 && ExtraHighManager::get().areMipmapsEnabled() &&
               gl().generateMipmap;
    }

    void upload(CCTexture2D* texture, void const* pixels) {
        auto const width = static_cast<GLsizei>(texture->getPixelsWide());
        auto const height = static_cast<GLsizei>(texture->getPixelsHigh());

        // initWithData left the texture bound. Level 1 has to exist before the pixels arrive.
        glBindTexture(GL_TEXTURE_2D, texture->getName());
        glTexParameteri(GL_TEXTURE_2D, kBaseLevel, 0);
        glTexParameteri(GL_TEXTURE_2D, kMaxLevelParam, kMaxLevel);
        glTexImage2D(
            GL_TEXTURE_2D, 1, GL_RGBA, width / 2, height / 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr
        );
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        gl().generateMipmap(GL_TEXTURE_2D);
        setFilters();
        texture->m_bHasMipmaps = true;
    }

    void addTo(CCTexture2D* texture) {
        if (!texture || texture->getName() == 0 || !ExtraHighManager::get().isMainThread() ||
            !isWanted(texture->getPixelsWide(), texture->getPixelsHigh())) {
            return;
        }
        auto const& fn = gl();
        GLuint const name = texture->getName();

        if (s_asyncLoadTextures.erase(name) > 0 && fn.hasDirectStateAccess()) {
            fn.textureParameteri(name, kBaseLevel, 0);
            fn.textureParameteri(name, kMaxLevelParam, kMaxLevel);
            fn.generateTextureMipmap(name);
            fn.textureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
            fn.textureParameteri(name, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            fn.textureParameterf(name, kLodBias, -0.25f);
            if (fn.maxAnisotropy > 1.0f) {
                fn.textureParameterf(name, kMaxAnisotropy, fn.maxAnisotropy);
            }
            texture->m_bHasMipmaps = true;
            return;
        }

        OpenGl::clearErrors();
        GLint previousBinding = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousBinding);
        glBindTexture(GL_TEXTURE_2D, name);

        GLint immutable = 0;
        glGetTexParameteriv(GL_TEXTURE_2D, kImmutableFormat, &immutable);
        if (glGetError() == GL_NO_ERROR && immutable == GL_TRUE) {
            GLint levels = 0;
            glGetTexParameteriv(GL_TEXTURE_2D, kImmutableLevels, &levels);
            (void)glGetError();
            if (levels <= kMaxLevel) {
                promoteImmutable(texture, previousBinding);
                return;
            }
        }

        glTexParameteri(GL_TEXTURE_2D, kBaseLevel, 0);
        glTexParameteri(GL_TEXTURE_2D, kMaxLevelParam, kMaxLevel);
        fn.generateMipmap(GL_TEXTURE_2D);
        if (glGetError() == GL_NO_ERROR) {
            setFilters();
            (void)glGetError();
            texture->m_bHasMipmaps = true;
        }
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousBinding));
    }

    void installAsyncLoadHook(void* addressInAsyncLoad) {
        HMODULE module = nullptr;
        MODULEINFO info{};
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                static_cast<LPCWSTR>(addressInAsyncLoad), &module) ||
            !GetModuleInformation(GetCurrentProcess(), module, &info, sizeof(info))) {
            return;
        }

        auto* glew = GetModuleHandleW(L"glew32.dll");
        auto* pointer = glew
            ? reinterpret_cast<TexStorage2DFn*>(GetProcAddress(glew, "__glewTexStorage2D"))
            : nullptr;
        if (!pointer || !*pointer || *pointer == &hookTexStorage2D) return;

        s_asyncLoadBegin = reinterpret_cast<uintptr_t>(info.lpBaseOfDll);
        s_asyncLoadEnd = s_asyncLoadBegin + info.SizeOfImage;
        s_origTexStorage2D = *pointer;
        *pointer = &hookTexStorage2D;
    }

    void clearAsyncLoadTextures() {
        s_asyncLoadTextures.clear();
    }
}
