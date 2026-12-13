/*
 * Copyright 2011-2022 Arx Libertatis Team (see the AUTHORS file)
 *
 * This file is part of Arx Libertatis.
 *
 * Arx Libertatis is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Arx Libertatis is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Arx Libertatis.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "graphics/opengl/GLTexture.h"

#include "graphics/Math.h"
#include "graphics/opengl/GLTextureStage.h"
#include "graphics/opengl/OpenGLRenderer.h"
#include "graphics/opengl/OpenGLUtil.h"
#include "core/Config.h"
#include "io/fs/FilePath.h"
#include "io/log/Logger.h"
#include "io/resource/PakReader.h"

#include <atomic>
#include <chrono>
#include <vector>
#include <string>
#include <mutex>
#include <new>
#include <cstring>

#include "TextureCache.h"
#include "AstcTextures.h"
#include "SDL_log.h"

#ifdef ANDROID
#include <android/log.h>
#endif

#ifdef ANDROID
extern bool g_useGLES2_0;
#else
static constexpr bool g_useGLES2_0 = false;
#endif

// Scratch memory of the ASTC compression, guarded by s_textureBuffersMutex. It grows to the largest texture being
// compressed and goes back to the system when the uploads stop for a while (trimTextureUploadMemoryIfIdle) and on low
// memory (releaseTextureUploadMemory); so do AstcTextures' codec contexts.
static std::vector<uint8_t> s_rgbaBuffer;     // the base level as RGBA, for the formats of fewer than 4 bytes a texel
static std::vector<uint8_t> s_astcBuffer;     // the compressed mip chain, compressed or from a cache
static std::mutex s_textureBuffersMutex;
// Set while this thread uses the buffers: the out of memory handler runs in the thread whose
// allocation failed and must not free them under the upload.
static thread_local bool s_usingTextureBuffers = false;
// Frames since the last ASTC upload, render thread only.
static unsigned s_framesSinceTextureUpload = 0;
// Set by the launcher through setTextureData() (JNA, on the java side's thread). The texture cache is started on the render
// thread with the next texture upload: started on the java side's thread it raced the render thread's use of it.
static std::atomic<bool> s_enableASTCTextureSupport(true);
static std::mutex s_textureCacheDirMutex;
static std::string s_textureCacheDir;
static std::atomic<bool> s_textureCacheStartRequested(false);
// ASTC file textures since the last report (trimTextureUploadMemoryIfIdle), render thread only: taken by source,
// uploaded otherwise (compressed or from the chain caches) and recorded by source
static unsigned s_sourceTaken = 0, s_astcUploaded = 0, s_sourceRecorded = 0;
static uint64_t s_sourceTakenNs = 0;

extern "C" {

// (an int: JNA passes a java 'boolean' as a 32 bit int, not as a C++ 'bool')
__attribute__((used))
__attribute__((visibility("default")))
void setTextureData(
        const int enableASTCTextureSupport,
        const char *pathToTextureCacheDir) {

    s_enableASTCTextureSupport =
            (enableASTCTextureSupport != 0);

    {
        std::lock_guard<std::mutex> lock(s_textureCacheDirMutex);
        s_textureCacheDir = (pathToTextureCacheDir) ? pathToTextureCacheDir : "";  // (JNA passes null for a null String)
    }

    s_textureCacheStartRequested = true;
}

}

// Render thread: starts the texture cache setTextureData() asked for, if it has not been yet
static void startRequestedTextureCache() {

    if (!s_textureCacheStartRequested.load(std::memory_order_relaxed) ||
        !s_textureCacheStartRequested.exchange(false)) {
        return;
    }

    std::string dir;
    {
        std::lock_guard<std::mutex> lock(s_textureCacheDirMutex);
        dir = s_textureCacheDir;
    }

    if (!dir.empty()) {
        TextureCache::Instance().Init(
                dir.c_str(),
                30ULL * 1024ULL * 1024ULL * 1024ULL
        );
    }

    SDL_Log("%s", astctex::Describe());
}

namespace {

struct TextureBuffersUser {
    TextureBuffersUser() { s_usingTextureBuffers = true; }
    ~TextureBuffersUser() { s_usingTextureBuffers = false; }
};

} // anonymous namespace

static size_t FreeTextureBuffersLocked() {

    const size_t bytes = s_rgbaBuffer.capacity() +
                         s_astcBuffer.capacity();

    // swap: clear() and resize(0) keep the capacity
    std::vector<uint8_t>().swap(s_rgbaBuffer);
    std::vector<uint8_t>().swap(s_astcBuffer);

    return bytes;
}

size_t releaseTextureUploadMemory() {

    size_t freed = 0;

    if (!s_usingTextureBuffers) {
        std::unique_lock<std::mutex> lock(s_textureBuffersMutex, std::try_to_lock);
        if (lock.owns_lock()) {
            freed += FreeTextureBuffersLocked();
        }
    }

    freed += TextureCache::Instance().TryClearRamCache();
    // the codec contexts no compression is using (about 10 MB each)
    freed += astctex::ReleaseMemory();

    return freed;
}

void trimTextureUploadMemoryIfIdle() {

    // 120 frames (2-4 seconds) without a texture upload: the level is loaded, the scratch memory goes
    // back to the system. A texture loaded later grows it again, only as large as that texture needs.
    const unsigned IDLE_FRAMES = 120;

    if (s_framesSinceTextureUpload > IDLE_FRAMES) {
        return;
    }

    if (++s_framesSinceTextureUpload <= IDLE_FRAMES) {
        return;
    }

    if (s_sourceTaken + s_astcUploaded > 0) {
        const astctex::Stats stats = astctex::TakeStats();
        SDL_Log("ASTC textures: %u taken by source in %.0f ms, %u uploaded (%u recorded by source); "
                "%u images (%.1f Mtexels) compressed in %.0f ms",
                s_sourceTaken, s_sourceTakenNs / 1e6, s_astcUploaded, s_sourceRecorded,
                stats.images, stats.texels / 1e6, stats.ms);
        s_sourceTaken = s_astcUploaded = s_sourceRecorded = 0;
        s_sourceTakenNs = 0;
    }

    std::unique_lock<std::mutex> lock(s_textureBuffersMutex, std::try_to_lock);
    if (lock.owns_lock()) {
        FreeTextureBuffersLocked();
    }
    astctex::ReleaseMemory();
}

// A failed operator new gives back what the texture caches hold and tries again; when there is
// nothing left to give, std::bad_alloc as without a handler. The handler must not allocate.
static void TextureMemoryNewHandler() {

    const size_t freed = releaseTextureUploadMemory();

#ifdef ANDROID
    SDL_Log( "Out of memory: %zu bytes of texture caches freed",freed);
#endif

    if (freed == 0) {
        throw std::bad_alloc();
    }
}

void installTextureMemoryNewHandler() {
    std::set_new_handler(TextureMemoryNewHandler);
}

// Exactly the size needed, without copying what the buffer had: resize() grows a vector to at
// least twice its capacity (16 MB for a 9 MB texture after an 8 MB one) and copies the old contents.
static uint8_t *EnsureBuffer(std::vector<uint8_t> &buffer, size_t size) {

    if (buffer.size() < size) {

        if (buffer.capacity() < size) {
            std::vector<uint8_t>().swap(buffer);
        }

        buffer.resize(size);
    }

    return buffer.data();
}

static inline size_t BytesPerPixel(Image::Format format) {

    switch (format) {
        case Image::Format_R8G8B8A8:
        case Image::Format_B8G8R8A8:
            return 4;
        case Image::Format_R8G8B8:
        case Image::Format_B8G8R8:
            return 3;
        case Image::Format_L8A8:
            return 2;
        case Image::Format_L8:
        case Image::Format_A8:
            return 1;
        default:
            return 0;
    }
}

// Every pixel opaque: the encoder takes the alpha as 255 (no bits spent on it, no noise in it).
static bool IsOpaque(const unsigned char *src, Image::Format format, size_t pixelCount) {

    size_t stride;
    size_t offset;

    switch (format) {
        case Image::Format_R8G8B8:
        case Image::Format_B8G8R8:
        case Image::Format_L8:
            return true;
        case Image::Format_R8G8B8A8:
        case Image::Format_B8G8R8A8:
            stride = 4;
            offset = 3;
            break;
        case Image::Format_L8A8:
            stride = 2;
            offset = 1;
            break;
        case Image::Format_A8:
            stride = 1;
            offset = 0;
            break;
        default:
            return false;
    }

    const unsigned char *alpha = src + offset;
    unsigned char all = 255;

    for (size_t i = 0; i < pixelCount; ++i) {
        all &= alpha[i * stride];
        if ((i & 1023) == 1023 && all != 255) {
            return false;
        }
    }

    return all == 255;
}

// The image as the 4 byte texels the encoder reads: R8G8B8A8 and B8G8R8A8 as they are (the encoder's swizzle takes
// either order), the others expanded to RGBA in s_rgbaBuffer (s_textureBuffersMutex held). Null for a format it does
// not know.
static const uint8_t *AstcSourceTexels(const unsigned char *src, Image::Format format, int width, int height,
                                       astctex::Order *order) {

    *order = astctex::Order::RGBA;

    if (format == Image::Format_R8G8B8A8) {
        return src;
    }
    if (format == Image::Format_B8G8R8A8) {
        *order = astctex::Order::BGRA;
        return src;
    }

    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    uint8_t *d = EnsureBuffer(s_rgbaBuffer, pixelCount * 4);
    const unsigned char *s = src;

    switch (format) {
        case Image::Format_R8G8B8:
            for (size_t i = 0; i < pixelCount; ++i, s += 3, d += 4) {
                d[0] = s[0];
                d[1] = s[1];
                d[2] = s[2];
                d[3] = 255;
            }
            break;
        case Image::Format_B8G8R8:
            for (size_t i = 0; i < pixelCount; ++i, s += 3, d += 4) {
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
                d[3] = 255;
            }
            break;
        case Image::Format_L8:
            for (size_t i = 0; i < pixelCount; ++i, s += 1, d += 4) {
                d[0] = d[1] = d[2] = s[0];
                d[3] = 255;
            }
            break;
        case Image::Format_A8:
            for (size_t i = 0; i < pixelCount; ++i, s += 1, d += 4) {
                d[0] = d[1] = d[2] = 255;
                d[3] = s[0];
            }
            break;
        case Image::Format_L8A8:
            for (size_t i = 0; i < pixelCount; ++i, s += 2, d += 4) {
                d[0] = d[1] = d[2] = s[0];
                d[3] = s[1];
            }
            break;
        default:
            return nullptr;
    }

    return s_rgbaBuffer.data();
}

// A level of the compressed chain: its size in texels (the GL level's), where it starts, its bytes (whole blocks)
struct AstcMipLevel {

    int width;
    int height;

    size_t offset;
    size_t compressedSize;
};

static inline void ComputeMipChain(
        int baseWidth,
        int baseHeight,
        astctex::Footprint footprint,
        std::vector<AstcMipLevel> &outLevels) {

    outLevels.clear();

    int width = baseWidth;
    int height = baseHeight;

    size_t offset = 0;

    for (;;) {

        AstcMipLevel level;

        level.width = width;
        level.height = height;
        level.offset = offset;
        level.compressedSize = astctex::LevelSize(width, height, footprint);

        outLevels.push_back(level);

        offset += level.compressedSize;

        if (width == 1 && height == 1) {
            break;
        }

        width = (width > 1) ? (width >> 1) : 1;
        height = (height > 1) ? (height >> 1) : 1;
    }
}

// The footprint of a file texture: the launcher's (MOBILERPGPACK_ASTC_BLOCK) for the world's textures, 4x4 for what is
// looked at 1:1 - the interface and every texture without mip levels (menus, fonts, the loading screens), where larger
// blocks smear the edges.
static astctex::Footprint AstcFootprintFor(bool wantMipmaps, const res::path &file) {

    if (!wantMipmaps || file.string().compare(0, 15, "graph/interface") == 0) {
        return astctex::DetailFootprint();
    }

    return astctex::WorldFootprint();
}

static void SetTextureSwizzle(GLint r, GLint g, GLint b, GLint a) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, r);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, g);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, b);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, a);
}

// What UploadAsAstc uploaded: the chain's key in the caches, its size, format and levels
struct AstcUploadInfo {
    uint64_t chainHash = 0;
    size_t chainSize = 0;
    GLenum astcFormat = GL_NONE;
    int numLevels = 0;
};

static bool UploadAstcChain(OpenGLRenderer *renderer, GLuint tex, const std::vector<AstcMipLevel> &levels,
                            int numLevels, GLenum astcFormat, const uint8_t *astcBlob);

/*
 * ASTC upload: the image compressed with its mip levels (AstcTextures), or the chain an earlier upload of the same
 * pixels left in the RAM or disk cache.
 *
 * IMPORTANT:
 *
 * This is a free/static function, therefore it cannot access
 * GLTexture::renderer directly.
 *
 * OpenGLRenderer is explicitly passed in from GLTexture::upload().
 */
static bool UploadAsAstc(
        OpenGLRenderer *renderer,
        GLuint tex,
        int width,
        int height,
        const unsigned char *srcData,
        Image::Format format,
        bool wantMipmaps,
        astctex::Footprint footprint,
        AstcUploadInfo *info = nullptr) {

    if (renderer == nullptr ||
        tex == GL_NONE ||
        srcData == nullptr ||
        width <= 0 ||
        height <= 0) {

        return false;
    }

    const size_t bytesPerPixel = BytesPerPixel(format);

    if (bytesPerPixel == 0) {
        return false;
    }

    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t rawSourceSize = pixelCount * bytesPerPixel;

    const bool opaque = IsOpaque(srcData, format, pixelCount);

    // (a linear format: Arx's shaders take the texels as they are, as from the RGBA8 textures)
    const GLenum astcFormat = static_cast<GLenum>(astctex::GLFormat(footprint, false));

    std::vector<AstcMipLevel> levels;

    ComputeMipChain(width, height, footprint, levels);

    const int numLevels = wantMipmaps ? static_cast<int>(levels.size()) : 1;

    size_t totalCompressedSize = 0;

    for (int i = 0; i < numLevels; ++i) {
        totalCompressedSize += levels[i].compressedSize;
    }

    // Computed once for both caches, it reads every byte of the image (64 bit multiplies, slow on
    // ARMv7). A texture without its mip levels is another entry: with one key for both, the disk
    // cache threw the entry away whenever the other kind of the same image was loaded. The image's
    // own format is part of it: the same bytes as L8 and as A8 are other textures.
    uint64_t hash = ComputeTextureHash(srcData, rawSourceSize, width, height,
                                       static_cast<int>(astcFormat));

    hash ^= (static_cast<uint64_t>(format) + 1) * 0xFF51AFD7ED558CCDULL;

    if (numLevels == 1 && levels.size() > 1) {
        hash ^= 0x9E3779B97F4A7C15ULL;
    }

    std::lock_guard<std::mutex> lock(s_textureBuffersMutex);

    TextureBuffersUser bufferUser;

    s_framesSinceTextureUpload = 0;

    // The caches read into the buffer the compression writes, one buffer less.
    EnsureBuffer(s_astcBuffer, totalCompressedSize);

    size_t cachedSize = 0;

    bool cacheHit =
            TextureCache::Instance().TryGetFromRamCache(hash, s_astcBuffer, &cachedSize) &&
            cachedSize == totalCompressedSize;

    if (!cacheHit) {

        cacheHit =
                TextureCache::Instance().TryGetCached(
                        hash,
                        width,
                        height,
                        static_cast<int>(astcFormat),
                        numLevels,
                        s_astcBuffer,
                        &cachedSize
                ) &&
                cachedSize == totalCompressedSize;

        if (cacheHit) {

            TextureCache::Instance().SaveToRamCache(
                    hash,
                    s_astcBuffer.data(),
                    cachedSize,
                    width,
                    height,
                    astcFormat
            );
        }
    }

    if (!cacheHit) {

        astctex::Order order;
        const uint8_t *texels = AstcSourceTexels(srcData, format, width, height, &order);

        if (texels == nullptr ||
            !astctex::EncodeChain(texels, width, height, 0, order, numLevels, footprint,
                                  astctex::Content::Color, opaque, s_astcBuffer.data())) {
            return false;
        }

        TextureCache::Instance().SaveToRamCache(
                hash,
                s_astcBuffer.data(),
                totalCompressedSize,
                width,
                height,
                astcFormat
        );

        TextureCache::Instance().SaveToCacheAsync(
                hash,
                width,
                height,
                static_cast<int>(astcFormat),
                numLevels,
                s_astcBuffer.data(),
                totalCompressedSize
        );
    }

    if (info != nullptr) {
        info->chainHash = hash;
        info->chainSize = totalCompressedSize;
        info->astcFormat = astcFormat;
        info->numLevels = numLevels;
    }

    return UploadAstcChain(renderer, tex, levels, numLevels, astcFormat, s_astcBuffer.data());
}

// The compressed chain (levels [0, numLevels)) into tex, its sampling set up. s_textureBuffersMutex held.
static bool UploadAstcChain(OpenGLRenderer *renderer, GLuint tex, const std::vector<AstcMipLevel> &levels,
                            int numLevels, GLenum astcFormat, const uint8_t *astcBlob) {

    glBindTexture(
            GL_TEXTURE_2D,
            tex
    );

    // (OpenGL ES 2.0 has no level range: the chain is complete down to 1x1, or a single level sampled without mips)
    if (!g_useGLES2_0) {

        glTexParameteri(
                GL_TEXTURE_2D,
                GL_TEXTURE_BASE_LEVEL,
                0
        );

        glTexParameteri(
                GL_TEXTURE_2D,
                GL_TEXTURE_MAX_LEVEL,
                numLevels - 1
        );
    }

    for (int i = 0;
         i < numLevels;
         ++i) {

        const AstcMipLevel &L =
                levels[i];

        // the level's own size in texels, its data whole blocks (the edge blocks padded by the encoder)
        glCompressedTexImage2D(
                GL_TEXTURE_2D,
                i,

                astcFormat,

                static_cast<GLsizei>(
                        L.width
                ),

                static_cast<GLsizei>(
                        L.height
                ),

                0,

                static_cast<GLsizei>(
                        L.compressedSize
                ),

                astcBlob +
                L.offset
        );

        const GLenum error =
                glGetError();

        if (error != GL_NO_ERROR) {

            SDL_Log(
                    "ASTC mip upload failed: "
                    "level=%d "
                    "size=%dx%d "
                    "format=0x%04X "
                    "compressedSize=%zu "
                    "error=0x%04X\n",

                    i,

                    L.width,
                    L.height,

                    static_cast<unsigned>(
                            astcFormat
                    ),

                    L.compressedSize,

                    static_cast<unsigned>(
                            error
                    )
            );

            return false;
        }
    }

    // the texture object may have had a one or two channel image before
    if (!g_useGLES2_0) {
        SetTextureSwizzle(GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA);
    }

    glTexParameteri(
            GL_TEXTURE_2D,
            GL_TEXTURE_MIN_FILTER,
            numLevels > 1
            ? GL_LINEAR_MIPMAP_LINEAR
            : GL_LINEAR
    );

    glTexParameteri(
            GL_TEXTURE_2D,
            GL_TEXTURE_MAG_FILTER,
            GL_LINEAR
    );

    if (numLevels > 1 &&
        renderer->getMaxAnisotropy() > 1.0f) {

        glTexParameterf(
                GL_TEXTURE_2D,
                GL_TEXTURE_MAX_ANISOTROPY_EXT,
                renderer->getMaxAnisotropy()
        );
    }

    return true;
}

/*
 * ASTC by source.
 *
 * What restore() and upload() make of a texture file - its ASTC chain, the texture's format, flags and sizes -
 * is the same for the same file bytes (a pak entry: the pak's path, size and time, the entry's place; a file on
 * the disk: its path, size and time), the same flags and color key setting, the same renderer and the same encoder
 * settings. A record under a key of those names the chain in the texture cache: the next load takes it without
 * reading the file, decoding the image or hashing its pixels.
 */

// Bump when what a load makes of a file changes in a way the key does not tell (decoding, processing, this record).
// 3: the chains are ASTC (AstcTextures), the encoder's revision and settings in the key; 2: ETC2 keyed on etcpak's
// revision; 1: ETC2 as etcpak made it.
static const uint32_t ASTC_SOURCE_VERSION = 3;

struct AstcSourceRecord {
    uint64_t chainHash;     // the chain in the caches (the RAM cache, TryGetCached)
    uint32_t chainSize;
    int32_t imageW;         // restore()'s image: m_size, m_format
    int32_t imageH;
    int32_t imageFormat;
    int32_t uploadFormat;   // m_format and m_flags after upload()'s conversions
    uint32_t flags;
    int32_t storedW;        // the upload: the stored size, the ASTC format (it names the footprint), the levels
    int32_t storedH;
    int32_t astcFormat;
    int32_t levels;
};

static uint64_t AstcSourceKey(OpenGLRenderer *renderer, const res::path &file, Texture::TextureFlags flags) {

    if (g_resources == nullptr) {
        return 0;
    }

    const std::string stamp = g_resources->sourceStamp(file);

    if (stamp.empty()) {
        return 0;
    }

    const uint32_t params[] = {
            ASTC_SOURCE_VERSION,
            astctex::EncoderRevision(),
            static_cast<uint32_t>(flags),
            (flags & Texture::ApplyColorKey) ? (config.video.colorkeyAntialiasing ? 1u : 2u) : 0u,
            renderer->hasIntensityTextures() ? 1u : 0u,
            renderer->hasBGRTextureTransfer() ? 1u : 0u,
            renderer->hasTextureNPOT() ? 1u : 0u,
            g_useGLES2_0 ? 1u : 0u,
    };

    std::string key = stamp;
    key += '\0';
    key += file.string();
    key.append(reinterpret_cast<const char *>(params), sizeof(params));

    const uint64_t hash = FNV1a_Hash(key.data(), key.size());
    return hash != 0 ? hash : 1;
}

static bool AstcSourceRecordValid(const AstcSourceRecord &rec, std::vector<AstcMipLevel> &levels) {

    astctex::Footprint footprint;
    bool srgb = false;

    if (rec.imageW <= 0 || rec.imageH <= 0 || rec.storedW < rec.imageW || rec.storedH < rec.imageH ||
        rec.storedW > 16384 || rec.storedH > 16384 || rec.levels < 1 || rec.levels > 16 ||
        !astctex::FromGLFormat(static_cast<uint32_t>(rec.astcFormat), &footprint, &srgb) || srgb ||
        rec.imageFormat < 0 || rec.imageFormat >= Image::Format_Num || rec.uploadFormat < 0 ||
        rec.uploadFormat >= Image::Format_Num ||
        BytesPerPixel(static_cast<Image::Format>(rec.imageFormat)) == 0 ||
        BytesPerPixel(static_cast<Image::Format>(rec.uploadFormat)) == 0) {
        return false;
    }

    ComputeMipChain(rec.storedW, rec.storedH, footprint, levels);

    if (rec.levels > static_cast<int>(levels.size())) {
        return false;
    }

    size_t size = 0;
    for (int i = 0; i < rec.levels; ++i) {
        size += levels[i].compressedSize;
    }

    return size == rec.chainSize;
}

bool GLTexture::restoreBySource() {

    m_sourceKey = 0;

    if (!s_enableASTCTextureSupport || !renderer->hasTextureASTC() || getFileName().empty()) {
        return false;
    }

    startRequestedTextureCache();

    const uint64_t startNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());

    const uint64_t key = AstcSourceKey(renderer, getFileName(), m_flags);

    if (key == 0) {
        return false;
    }

    m_sourceKey = key;    // (not found: upload() records the chain under it)

    AstcSourceRecord rec;
    std::vector<AstcMipLevel> levels;

    if (!TextureCache::Instance().TryGetSourceRecord(key, &rec, sizeof(rec)) || !AstcSourceRecordValid(rec, levels)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(s_textureBuffersMutex);

    TextureBuffersUser bufferUser;

    s_framesSinceTextureUpload = 0;

    EnsureBuffer(s_astcBuffer, rec.chainSize);

    size_t cachedSize = 0;

    bool found = TextureCache::Instance().TryGetFromRamCache(rec.chainHash, s_astcBuffer, &cachedSize) &&
                 cachedSize == rec.chainSize;

    if (!found) {
        found = TextureCache::Instance().TryGetCached(rec.chainHash, rec.storedW, rec.storedH, rec.astcFormat,
                                                      rec.levels, s_astcBuffer, &cachedSize) &&
                cachedSize == rec.chainSize;
        if (found) {
            TextureCache::Instance().SaveToRamCache(rec.chainHash, s_astcBuffer.data(), cachedSize,
                                                    rec.storedW, rec.storedH, rec.astcFormat);
        }
    }

    if (!found) {
        return false;    // (its chain is gone: made again, recorded again)
    }

    // As restore() and upload() leave the texture
    const TextureFlags flags = m_flags;
    m_format = static_cast<Image::Format>(rec.imageFormat);
    m_size = Vec2i(rec.imageW, rec.imageH);

    destroy();

    if (!create() || getStoredSize() != Vec2i(rec.storedW, rec.storedH)) {
        m_flags = flags;
        return false;
    }

    m_format = static_cast<Image::Format>(rec.uploadFormat);
    m_flags = TextureFlags::load(rec.flags);

    glBindTexture(GL_TEXTURE_2D, tex);
    renderer->GetTextureStage(0)->current = this;

    if (!UploadAstcChain(renderer, tex, levels, rec.levels, static_cast<GLenum>(rec.astcFormat),
                         s_astcBuffer.data())) {
        m_flags = flags;
        return false;
    }

    const bool wantsMip = hasMipmaps();
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, wantsMip ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    m_sourceKey = 0;
    s_sourceTaken++;
    s_sourceTakenNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()) - startNs;
    return true;
}

GLTexture::GLTexture(
        OpenGLRenderer *_renderer)

        : renderer(_renderer),
          tex(GL_NONE),
          wrapMode(TextureStage::WrapRepeat),
          minFilter(TextureStage::FilterLinear),
          magFilter(TextureStage::FilterNearest),
          isNPOT(false) {
}

GLTexture::~GLTexture() {
    destroy();
}

bool GLTexture::create() {

    arx_assert_msg(
            tex == GL_NONE,
            "leaking OpenGL texture"
    );

    glGenTextures(
            1,
            &tex
    );

    wrapMode =
            TextureStage::WrapRepeat;

    minFilter =
            TextureStage::FilterNearest;

    magFilter =
            TextureStage::FilterLinear;

    Vec2i nextPowerOfTwo(
            GetNextPowerOf2(
                    unsigned(
                            getSize().x
                    )
            ),

            GetNextPowerOf2(
                    unsigned(
                            getSize().y
                    )
            )
    );

    m_storedSize =
            renderer->hasTextureNPOT()
            ? getSize()
            : nextPowerOfTwo;

    isNPOT =
            (getSize() != nextPowerOfTwo);

    return (
            tex != GL_NONE
    );
}

void GLTexture::upload() {

    arx_assert(
            tex != GL_NONE
    );

    // (restore()'s image, before the conversions below: a source record keeps it)
    const Image::Format imageFormat = m_format;
    const Vec2i imageSize = m_size;
    const uint64_t sourceKey = m_sourceKey;
    m_sourceKey = 0;

    glBindTexture(
            GL_TEXTURE_2D,
            tex
    );

    renderer->GetTextureStage(0)->current =
            this;

    if (!renderer->hasIntensityTextures() &&
        isIntensity()) {

        arx_assert(
                getFormat() ==
                Image::Format_L8
        );

        Image converted;

        // Convert only the decoded image dimensions here. The upload paths
        // extend it to the stored size later when NPOT padding is required.
        converted.create(
                m_image.getWidth(),
                m_image.getHeight(),
                Image::Format_L8A8
        );

        unsigned char *input =
                m_image.getData();

        unsigned char *end =
                input +
                m_image.getWidth() *
                m_image.getHeight();

        unsigned char *output =
                converted.getData();

        for (; input != end; ++input) {

            *output++ = *input;
            *output++ = *input;
        }

        m_image =
                converted;

        m_format =
                Image::Format_L8A8;

        m_flags &=
                ~Intensity;
    }

    if (!renderer->hasBGRTextureTransfer() &&
        (
                getFormat() ==
                Image::Format_B8G8R8 ||

                getFormat() ==
                Image::Format_B8G8R8A8
        )) {

        Image::Format rgbFormat =
                getFormat() ==
                Image::Format_B8G8R8

                ? Image::Format_R8G8B8

                : Image::Format_R8G8B8A8;

        m_image.convertTo(
                rgbFormat
        );

        m_format =
                rgbFormat;
    }

    if (getStoredSize() != getSize()) {

        m_flags &=
                ~HasMipmaps;
    }

    const bool isSupportedForAstc =
            (
                    m_format ==
                    Image::Format_R8G8B8A8 ||

                    m_format ==
                    Image::Format_B8G8R8A8 ||

                    m_format ==
                    Image::Format_R8G8B8 ||

                    m_format ==
                    Image::Format_B8G8R8 ||

                    m_format ==
                    Image::Format_L8 ||

                    m_format ==
                    Image::Format_A8 ||

                    m_format ==
                    Image::Format_L8A8
            );

    startRequestedTextureCache();

    // ASTC only for textures loaded from files. Textures built at runtime (font glyph
    // atlases, procedural images) change while the game runs: compressing them on the
    // CPU again for every update costs time and fills the disk cache with one entry per
    // version.
    if (renderer->hasTextureASTC() &&
        s_enableASTCTextureSupport &&
        isSupportedForAstc &&
        !getFileName().empty() &&
        m_image.isValid()) {

        const int storedW =
                static_cast<int>(
                        getStoredSize().x
                );

        const int storedH =
                static_cast<int>(
                        getStoredSize().y
                );

        const unsigned char *srcData =
                m_image.getData();

        Image extended;

        // Pad to the renderer's actual stored size only (a power of two without NPOT support).
        // The ASTC levels keep their own sizes, the encoder pads the edge blocks itself.
        if (getStoredSize() != getSize()) {

            extended.create(
                    static_cast<size_t>(storedW),
                    static_cast<size_t>(storedH),
                    m_image.getFormat()
            );

            extended.extendClampToEdgeBorder(
                    m_image
            );

            srcData =
                    extended.getData();
        }

        const bool wantsMip =
                hasMipmaps();

        AstcUploadInfo uploadInfo;

        if (UploadAsAstc(
                renderer,
                tex,
                storedW,
                storedH,
                srcData,
                m_format,
                wantsMip,
                AstcFootprintFor(wantsMip, getFileName()),
                &uploadInfo)) {

            s_astcUploaded++;

            if (sourceKey != 0 && uploadInfo.chainHash != 0) {
                // the next load of the file takes this chain by source (restoreBySource)
                AstcSourceRecord rec;
                memset(&rec, 0, sizeof(rec));
                rec.chainHash = uploadInfo.chainHash;
                rec.chainSize = static_cast<uint32_t>(uploadInfo.chainSize);
                rec.imageW = imageSize.x;
                rec.imageH = imageSize.y;
                rec.imageFormat = static_cast<int32_t>(imageFormat);
                rec.uploadFormat = static_cast<int32_t>(m_format);
                rec.flags = static_cast<uint32_t>(m_flags);
                rec.storedW = storedW;
                rec.storedH = storedH;
                rec.astcFormat = static_cast<int32_t>(uploadInfo.astcFormat);
                rec.levels = uploadInfo.numLevels;
                TextureCache::Instance().SaveSourceRecordAsync(sourceKey, &rec, sizeof(rec));
                s_sourceRecorded++;
            }

            glTexParameteri(
                    GL_TEXTURE_2D,
                    GL_TEXTURE_MIN_FILTER,
                    wantsMip
                    ? GL_LINEAR_MIPMAP_LINEAR
                    : GL_LINEAR
            );

            glTexParameteri(
                    GL_TEXTURE_2D,
                    GL_TEXTURE_MAG_FILTER,
                    GL_LINEAR
            );

            return;
        }
    }

#ifdef ANDROID
    // GLES has no BGR transfer and no intensity textures: by now B8G8R8(A8) images are R8G8B8(A8)
    // and intensity ones L8A8, see above. RGBA and RGB images go up as they are, every image was
    // copied to RGBA before. On GLES 3 one and two channel images go to GL_R8 / GL_RG8 and the
    // swizzle gives what the RGBA copy had: the font pages (A8, uploaded again for new glyphs) take
    // a quarter of the memory and no copy.
    Image glesImage;
    const Image *uploadImage = &m_image;
    GLint internal = GL_NONE;
    GLenum format = GL_NONE;
    GLint swizzle[4] = { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA };
    const Image::Format sourceFormat = m_image.getFormat();

    if (!isIntensity() && sourceFormat == Image::Format_R8G8B8A8) {
        internal = g_useGLES2_0 ? GL_RGBA : GL_RGBA8;
        format = GL_RGBA;
    } else if (!isIntensity() && sourceFormat == Image::Format_R8G8B8) {
        internal = g_useGLES2_0 ? GL_RGB : GL_RGB8;
        format = GL_RGB;
    } else if (!g_useGLES2_0 && !isIntensity() && sourceFormat == Image::Format_L8A8) {
        internal = GL_RG8;
        format = GL_RG;
        swizzle[0] = swizzle[1] = swizzle[2] = GL_RED;
        swizzle[3] = GL_GREEN;
    } else if (!g_useGLES2_0 && !isIntensity() && sourceFormat == Image::Format_L8) {
        internal = GL_R8;
        format = GL_RED;
        swizzle[0] = swizzle[1] = swizzle[2] = GL_RED;
        swizzle[3] = GL_ONE;
    } else if (!g_useGLES2_0 && !isIntensity() && sourceFormat == Image::Format_A8) {
        internal = GL_R8;
        format = GL_RED;
        swizzle[0] = swizzle[1] = swizzle[2] = GL_ONE;
        swizzle[3] = GL_RED;
    } else {
        // OpenGL ES 2.0 feature level: the RGBA copy as before.
        glesImage.create(m_image.getWidth(), m_image.getHeight(), Image::Format_R8G8B8A8);
        const unsigned char * source = m_image.getData();
        unsigned char * destination = glesImage.getData();
        const size_t pixelCount = m_image.getWidth() * m_image.getHeight();

        for(size_t i = 0; i < pixelCount; ++i) {
            const unsigned char * src = source;
            unsigned char * dst = destination;
            if(isIntensity()) {
                const unsigned char intensity = src[0];
                dst[0] = intensity;
                dst[1] = intensity;
                dst[2] = intensity;
                dst[3] = intensity;
            } else switch(sourceFormat) {
                case Image::Format_L8: {
                    const unsigned char luminance = src[0];
                    dst[0] = luminance;
                    dst[1] = luminance;
                    dst[2] = luminance;
                    dst[3] = 255;
                    break;
                }
                case Image::Format_A8:
                    dst[0] = dst[1] = dst[2] = 255;
                    dst[3] = src[0];
                    break;
                case Image::Format_L8A8: {
                    const unsigned char luminance = src[0];
                    dst[0] = luminance;
                    dst[1] = luminance;
                    dst[2] = luminance;
                    dst[3] = src[1];
                    break;
                }
                case Image::Format_R8G8B8:
                    dst[0] = src[0];
                    dst[1] = src[1];
                    dst[2] = src[2];
                    dst[3] = 255;
                    break;
                case Image::Format_B8G8R8:
                    dst[0] = src[2];
                    dst[1] = src[1];
                    dst[2] = src[0];
                    dst[3] = 255;
                    break;
                case Image::Format_R8G8B8A8:
                    dst[0] = src[0];
                    dst[1] = src[1];
                    dst[2] = src[2];
                    dst[3] = src[3];
                    break;
                case Image::Format_B8G8R8A8:
                    dst[0] = src[2];
                    dst[1] = src[1];
                    dst[2] = src[0];
                    dst[3] = src[3];
                    break;
                default:
                    LogError << "Unsupported source texture format for OpenGL ES";
                    return;
            }
            source += m_image.getNumChannels();
            destination += 4;
        }

        uploadImage = &glesImage;
        internal = g_useGLES2_0 ? GL_RGBA : GL_RGBA8;
        format = GL_RGBA;
    }

    if (!g_useGLES2_0) {
        // also back to the identity when the texture object had a one or two channel image
        SetTextureSwizzle(swizzle[0], swizzle[1], swizzle[2], swizzle[3]);
    }

    const Image &textureImage = *uploadImage;
#else
    GLint internalUnsized;
    GLint internalSized;
    GLenum format;

    if (isIntensity()) {
        internalUnsized = GL_INTENSITY;
        internalSized = GL_INTENSITY8;
        format = GL_RED;
    } else if (getFormat() == Image::Format_L8) {
        internalUnsized = GL_LUMINANCE;
        internalSized = GL_LUMINANCE8;
        format = GL_LUMINANCE;
    } else if (getFormat() == Image::Format_A8) {
        internalUnsized = GL_ALPHA;
        internalSized = GL_ALPHA8;
        format = GL_ALPHA;
    } else if (getFormat() == Image::Format_L8A8) {
        internalUnsized = GL_LUMINANCE_ALPHA;
        internalSized = GL_LUMINANCE8_ALPHA8;
        format = GL_LUMINANCE_ALPHA;
    } else if (getFormat() == Image::Format_R8G8B8) {
        internalUnsized = GL_RGB;
        internalSized = GL_RGB8;
        format = GL_RGB;
    } else if (getFormat() == Image::Format_B8G8R8) {
        internalUnsized = GL_RGB;
        internalSized = GL_RGB8;
        format = GL_BGR;
    } else if (getFormat() == Image::Format_R8G8B8A8) {
        internalUnsized = GL_RGBA;
        internalSized = GL_RGBA8;
        format = GL_RGBA;
    } else if (getFormat() == Image::Format_B8G8R8A8) {
        internalUnsized = GL_RGBA;
        internalSized = GL_RGBA8;
        format = GL_BGRA;
    } else {
        arx_assert_msg(false, "Unsupported image format: %ld", long(getFormat()));
        return;
    }

    GLint internal = renderer->hasSizedTextureFormats() ? internalSized : internalUnsized;
    const Image &textureImage = m_image;
#endif

    const bool generateMipmaps = hasMipmaps();
    if(generateMipmaps) {
#ifndef ANDROID
        glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_TRUE);
#endif
        if(renderer->getMaxAnisotropy() > 1.f) {
            glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT,
                            renderer->getMaxAnisotropy());
        }
    } else {
#ifndef ANDROID
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
#else
        if(!g_useGLES2_0) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        }
#endif
    }

    if (getStoredSize() != getSize()) {

        Image extended;

        extended.create(
                size_t(getStoredSize().x),
                size_t(getStoredSize().y),
                textureImage.getFormat()
        );

        extended.extendClampToEdgeBorder(textureImage);

        glTexImage2D(
                GL_TEXTURE_2D,
                0,
                internal,
                getStoredSize().x,
                getStoredSize().y,
                0,
                format,
                GL_UNSIGNED_BYTE,
                extended.getData()
        );

    } else {

        glTexImage2D(
                GL_TEXTURE_2D,
                0,
                internal,
                getSize().x,
                getSize().y,
                0,
                format,
                GL_UNSIGNED_BYTE,
                textureImage.getData()
        );
    }

#ifdef ANDROID
    if(generateMipmaps) {
        glGenerateMipmap(GL_TEXTURE_2D);
    }
#endif
}

void GLTexture::destroy() {

    if (tex) {

        glDeleteTextures(
                1,
                &tex
        );

        tex =
                GL_NONE;
    }

    for (size_t i = 0;
         i < renderer->getTextureStageCount();
         ++i) {

        GLTextureStage *stage =
                renderer->GetTextureStage(i);

        if (stage->tex == this) {
            stage->tex = nullptr;
        }

        if (stage->current == this) {
            stage->current = nullptr;
        }
    }
}

static const GLint arxToGlWrapMode[] = {

        GL_REPEAT,
        GL_MIRRORED_REPEAT,
        GL_CLAMP_TO_EDGE
};

static const GLint arxToGlFilter[][2] = {

        {
                GL_NEAREST,
                GL_LINEAR
        },

        {
                GL_NEAREST_MIPMAP_LINEAR,
                GL_LINEAR_MIPMAP_LINEAR
        }
};

void GLTexture::apply(
        GLTextureStage *stage) {

    arx_assert(
            stage != nullptr
    );

    arx_assert(
            stage->tex == this
    );

#ifdef ANDROID
    // GLES 3.0 and GLES 2.0 with OES_texture_npot support repeat and mirror
    // wrapping for NPOT textures. Keep the clamp fallback only when the
    // renderer had to pad the texture to a power-of-two size.
    const bool canWrapNPOT = renderer->hasTextureNPOT();
#else
    const bool canWrapNPOT = false;
#endif

    TextureStage::WrapMode newWrapMode =
            (!isNPOT || canWrapNPOT)
            ? stage->getWrapMode()
            : TextureStage::WrapClamp;

    if (newWrapMode != wrapMode) {

        wrapMode =
                newWrapMode;

        GLint glwrap =
                arxToGlWrapMode[
                        wrapMode
                ];

        glTexParameteri(
                GL_TEXTURE_2D,
                GL_TEXTURE_WRAP_T,
                glwrap
        );

        glTexParameteri(
                GL_TEXTURE_2D,
                GL_TEXTURE_WRAP_S,
                glwrap
        );
    }

    if (stage->getMinFilter() != minFilter) {

        minFilter =
                stage->getMinFilter();

        const int mipFilter =
                hasMipmaps()
                ? 1
                : 0;

        glTexParameteri(
                GL_TEXTURE_2D,
                GL_TEXTURE_MIN_FILTER,
                arxToGlFilter[
                        mipFilter
                ][
                        minFilter
                ]
        );
    }

    if (stage->getMagFilter() != magFilter) {

        magFilter =
                stage->getMagFilter();

        glTexParameteri(
                GL_TEXTURE_2D,
                GL_TEXTURE_MAG_FILTER,
                arxToGlFilter[
                        0
                ][
                        magFilter
                ]
        );
    }
}

void GLTexture::updateMaxAnisotropy() {

    if (hasMipmaps()) {

        glBindTexture(
                GL_TEXTURE_2D,
                tex
        );

        renderer->GetTextureStage(0)->current =
                this;

        glTexParameterf(
                GL_TEXTURE_2D,
                GL_TEXTURE_MAX_ANISOTROPY_EXT,
                renderer->getMaxAnisotropy()
        );
    }
}
