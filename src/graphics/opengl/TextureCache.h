#pragma once
#include <unordered_map>
#include <string>
#include <mutex>
#include <queue>
#include <thread>
#include <condition_variable>
#include <atomic>
#include <list>
#include <unordered_set>
#include <iostream>
#include <vector>
#include <cstdint>

#include "platform/Platform.h"

inline uint64_t FNV1a_Hash(const void* data, size_t size) {
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(data);
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

#include "AstcTextures.h"

// The ASTC chains are found by a hash the encoder's revision is part of (astctex::EncoderRevision: astc-encoder's
// version, the interface's revision, the launcher's quality and footprint): another encoder or setting makes other
// keys, the old chains are evicted unused. The format hashed is the GL format, which names the footprint.

inline uint64_t ComputeTextureHash(const void* pixels, size_t pixelBytes,
                                   int width, int height, int format) {
    uint64_t h = FNV1a_Hash(pixels, pixelBytes);
    h ^= FNV1a_Hash(&width, sizeof(width));
    h ^= FNV1a_Hash(&height, sizeof(height));
    h ^= FNV1a_Hash(&format, sizeof(format));
    const uint32_t encoderRevision = astctex::EncoderRevision();
    h ^= FNV1a_Hash(&encoderRevision, sizeof(encoderRevision)) * 31;
    return h;
}

struct RamCacheEntry {
    uint64_t hash;
    uint8_t* blobData;
    size_t blobSize;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint64_t lastAccessTime;
    size_t size;                // the memory the entry holds, see BufferPool::AllocationSize
};

struct CacheEntry {
    uint64_t hash;
    std::string filename;
    uint64_t lastAccessTime;
    size_t size;
};

struct CacheWriteJob {
    std::string cachePath;
    std::string tempPath;
    uint8_t* blobData;
    size_t blobSize;
    uint64_t hash;
    uint32_t width;
    uint32_t height;
    uint32_t mipCount;
    uint32_t format;
    uint64_t timestamp;
    std::vector<uint8_t> record;    // not empty: a source record (its key in hash), no texture data
};

class TextureCache {
public:
    static TextureCache& Instance();

    // 64 bit sizes: in a 32 bit process a size_t limit of 30 GB wrapped to 2 GB.
    void Init(const char* cacheDir, uint64_t maxSizeBytes = 512ULL * 1024ULL * 1024ULL);
    void Shutdown();

    bool TryGetCached(const char* textureName,
                          const void* dxtData, size_t dxtSize,
                          int width, int height, int format, int mipCount,
                          std::vector<uint8_t>& outBuffer, size_t* outSize);

    // The same with the hash of ComputeTextureHash computed once by the caller: it reads every byte
    // of the source image, which is slow with 64 bit multiplies on ARMv7.
    bool TryGetCached(uint64_t hash, int width, int height, int format, int mipCount,
                          std::vector<uint8_t>& outBuffer, size_t* outSize);

    void SaveToCacheAsync(const char* textureName,
                          const void* dxtData, size_t dxtSize,
                          int width, int height, int format, int mipCount,
                          const void* blobData, size_t blobSize);

    void SaveToCacheAsync(uint64_t hash, int width, int height, int format, int mipCount,
                          const void* blobData, size_t blobSize);

    // By source (GLTexture::restoreBySource): a small record under a key of a texture's file and processing,
    // naming its chain in this cache, so that the next load neither decodes the image nor hashes it.
    // <cacheDir>/source/<key>.src, written by the worker; read once, then kept in memory.
    bool TryGetSourceRecord(uint64_t key, void* record, size_t size);
    void SaveSourceRecordAsync(uint64_t key, const void* record, size_t size);

    size_t GetPendingJobsCount() const { return m_pendingJobs.load(); }
    void Flush();

    bool TryGetFromRamCache(uint64_t hash,
                            std::vector<uint8_t>& outBuffer, size_t* outSize);

    void SaveToRamCache(uint64_t hash, const void* blobData, size_t blobSize,
                        uint32_t width, uint32_t height, uint32_t format);
    void EvictRamCacheIfNeeded();
    size_t GetRamCacheSize() const { return m_ramCacheCurrentSize; }
    void ClearRamCache();
    // ClearRamCache without waiting for the lock, for the out of memory handler (the failed
    // allocation may come from inside the cache) and for the low memory event of another thread.
    // Returns the bytes given back to the system.
    size_t TryClearRamCache();
    void ForceEvictRamCache(float fraction);

private:
    TextureCache() = default;
    ~TextureCache() {
        // A way out that skipped Shutdown() must not destroy a running std::thread (std::terminate)
        if (m_workerThread.joinable()) {
            Shutdown();
        }
    }

    std::string GetCachePath(uint64_t hash);
    std::string GetSourcePath(uint64_t key);    // m_indexMutex held
    bool ValidateCacheFile(const char* path, uint64_t expectedHash,
                           int expectedWidth, int expectedHeight,
                           int expectedFormat, int expectedMipCount);

    void WorkerThreadFunc();
    void ProcessJob(const CacheWriteJob& job);
    void EvictIfNeeded();
    void ReleaseRamCacheEntriesLocked();

    std::string m_cacheDir;
    uint64_t m_maxSizeBytes = 0;
    uint64_t m_currentSizeBytes = 0;
    std::unordered_map<std::string, CacheEntry> m_entries;
    std::mutex m_indexMutex;
    bool m_initialized = false;

    std::mutex m_queueMutex;
    std::condition_variable m_queueCV;
    std::queue<CacheWriteJob> m_jobQueue;
    std::thread m_workerThread;
    std::atomic<bool> m_shutdownRequested{false};
    std::atomic<size_t> m_pendingJobs{0};
    std::atomic<size_t> m_maxQueueSize{64};

    // Every queued job holds a copy of its texture until it is on disk. Counting jobs only let a
    // level load queue 64 copies, hundreds of MB in power of two buffers: past this many bytes
    // SaveToCacheAsync waits for the writer instead. Guarded by m_queueMutex.
    size_t m_pendingBytes = 0;
    std::condition_variable m_jobDoneCV;
#if ARX_LOW_MEMORY
    static constexpr size_t m_maxPendingBytes = 16 * 1024 * 1024;
#else
    static constexpr size_t m_maxPendingBytes = 64 * 1024 * 1024;
#endif

    // the source records read or written in this run, the keys found to have none
    std::mutex m_sourceMutex;
    std::unordered_map<uint64_t, std::vector<uint8_t>> m_sourceRecords;
    std::unordered_set<uint64_t> m_sourceMissing;

    std::unordered_map<uint64_t, std::list<RamCacheEntry>::iterator> m_ramCacheIndex;
    std::list<RamCacheEntry> m_ramCacheList;
    std::mutex m_ramCacheMutex;
    // It only spares reading the disk cache again, the textures are in GL memory already: on ARMv7
    // 200 MB of it was a good part of what the process can have at all.
#if ARX_LOW_MEMORY
    size_t m_ramCacheMaxSize = 16 * 1024 * 1024;
#else
    size_t m_ramCacheMaxSize = 200 * 1024 * 1024;
#endif
    size_t m_ramCacheCurrentSize = 0;
};
