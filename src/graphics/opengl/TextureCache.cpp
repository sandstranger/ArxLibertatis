#include "TextureCache.h"

#include <fstream>
#include <filesystem>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <atomic>
#include <mutex>
#include <vector>
#include <queue>
#include <thread>
#include <condition_variable>
#include <algorithm>
#include <new>
#include <pthread.h>
#include <sched.h>
#include <sys/stat.h>
#include "SDL_log.h"

const static bool g_enableTextureCache = true;
static const char CACHE_MAGIC[4] = {'T', 'C', '0', '1'};
// 2: the chains are ASTC (AstcTextures, app/src/main/jni/astcencsources); version 1 held etcpak's ETC2
static const uint32_t CACHE_VERSION = 2;
// A source record (GLTexture.cpp has its own version of what one holds)
static const char SOURCE_MAGIC[4] = {'T', 'S', 'R', '1'};
static const uint32_t SOURCE_VERSION = 1;

class BufferPool {
public:
    static BufferPool& Instance() {
        static BufferPool instance;
        return instance;
    }

    // What a request really takes: it is rounded up to a power of two bucket.
    static size_t AllocationSize(size_t requestedSize) {
        size_t bucketSize = RoundUpToPowerOfTwo(requestedSize);
        if (bucketSize < 4096) bucketSize = 4096;
        return bucketSize;
    }

    uint8_t* Acquire(size_t requestedSize) {
        if (requestedSize == 0) return nullptr;

        const size_t bucketSize = AllocationSize(requestedSize);
        const size_t idx = GetBucketIndex(bucketSize);
        if (idx >= NUM_BUCKETS) return nullptr;

        Bucket& bucket = m_buckets[idx];
        {
            std::lock_guard<std::mutex> lock(bucket.mutex);
            if (!bucket.freeBuffers.empty()) {
                uint8_t* buf = bucket.freeBuffers.back();
                bucket.freeBuffers.pop_back();
                m_freeBytes.fetch_sub(bucketSize, std::memory_order_relaxed);
                return buf;
            }
        }

        // Outside the lock: a failed allocation runs the out of memory handler, which trims the pool.
        uint8_t* newBuf = new (std::nothrow) uint8_t[bucketSize];
        if (!newBuf) return nullptr;
        m_totalAllocated.fetch_add(bucketSize, std::memory_order_relaxed);
        return newBuf;
    }

    void Release(uint8_t* buf, size_t originalRequestedSize) {
        if (!buf) return;

        const size_t bucketSize = AllocationSize(originalRequestedSize);
        const size_t idx = GetBucketIndex(bucketSize);

        if (idx < NUM_BUCKETS) {
            Bucket& bucket = m_buckets[idx];
            std::lock_guard<std::mutex> lock(bucket.mutex);
            // A few buffers stay for reuse, the rest goes back to the system: the pool used to keep
            // the most it ever had (every texture the RAM cache and the disk writer ever held).
            if (m_freeBytes.load(std::memory_order_relaxed) + bucketSize <= MAX_FREE_BYTES) {
                try {
                    bucket.freeBuffers.push_back(buf);
                    m_freeBytes.fetch_add(bucketSize, std::memory_order_relaxed);
                    return;
                } catch (const std::bad_alloc&) {
                    // delete it below
                }
            }
        }

        delete[] buf;
        m_totalAllocated.fetch_sub(bucketSize, std::memory_order_relaxed);
    }

    size_t GetTotalAllocated() const { return m_totalAllocated.load(std::memory_order_relaxed); }

    // Gives the buffers kept for reuse back to the system. Buckets in use by another thread are
    // skipped: this runs on low memory, also from the out of memory handler.
    size_t TrimFree() {
        size_t freed = 0;
        for (size_t idx = 0; idx < NUM_BUCKETS; ++idx) {
            Bucket& bucket = m_buckets[idx];
            std::unique_lock<std::mutex> lock(bucket.mutex, std::try_to_lock);
            if (!lock.owns_lock()) continue;

            const size_t bucketSize = static_cast<size_t>(4096) << idx;
            for (uint8_t* buf : bucket.freeBuffers) {
                delete[] buf;
                freed += bucketSize;
            }
            std::vector<uint8_t*>().swap(bucket.freeBuffers);
        }
        m_freeBytes.fetch_sub(freed, std::memory_order_relaxed);
        m_totalAllocated.fetch_sub(freed, std::memory_order_relaxed);
        return freed;
    }

    // The buffers in use belong to the RAM cache entries and the queued disk writes, they give them back.
    void Shutdown() {
        for (size_t idx = 0; idx < NUM_BUCKETS; ++idx) {
            Bucket& bucket = m_buckets[idx];
            std::lock_guard<std::mutex> lock(bucket.mutex);
            const size_t bucketSize = static_cast<size_t>(4096) << idx;
            for (uint8_t* buf : bucket.freeBuffers) {
                delete[] buf;
                m_freeBytes.fetch_sub(bucketSize, std::memory_order_relaxed);
                m_totalAllocated.fetch_sub(bucketSize, std::memory_order_relaxed);
            }
            std::vector<uint8_t*>().swap(bucket.freeBuffers);
        }
    }

private:
    BufferPool() = default;
    ~BufferPool() { Shutdown(); }

    static inline size_t RoundUpToPowerOfTwo(size_t v) {
        if (v <= 1) return 1;
        return (size_t)1 << (64 - __builtin_clzll(v - 1));
    }

    static inline size_t GetBucketIndex(size_t size) {
        return 63 - __builtin_clzll(size) - 12;
    }

    struct Bucket {
        std::vector<uint8_t*> freeBuffers;
        std::mutex mutex;
    };

#if ARX_LOW_MEMORY
    static constexpr size_t MAX_FREE_BYTES = 4 * 1024 * 1024;
#else
    static constexpr size_t MAX_FREE_BYTES = 32 * 1024 * 1024;
#endif
    static constexpr size_t NUM_BUCKETS = 20;
    Bucket m_buckets[NUM_BUCKETS];
    std::atomic<size_t> m_totalAllocated{0};
    std::atomic<size_t> m_freeBytes{0};
};


#pragma pack(push, 1)
struct CacheHeader {
    char magic[4];
    uint32_t version;
    uint64_t hash;
    uint32_t width;
    uint32_t height;
    uint32_t mipCount;
    uint32_t format;
    uint64_t timestamp;
    uint32_t dataSize;
};

struct SourceHeader {
    char magic[4];
    uint32_t version;
    uint64_t key;
    uint32_t size;
};
#pragma pack(pop)

TextureCache& TextureCache::Instance() {
    static TextureCache instance;
    return instance;
}

void TextureCache::Init(const char* cacheDir, uint64_t maxSizeBytes) {
    std::lock_guard<std::mutex> lock(m_indexMutex);
    if (m_initialized) return;
    m_cacheDir = cacheDir;
    m_maxSizeBytes = maxSizeBytes;
    std::filesystem::path cachePath(m_cacheDir);
    std::error_code ec;
    std::filesystem::create_directories(cachePath, ec);
    std::filesystem::create_directories(cachePath / "source", ec);
    m_currentSizeBytes = 0;

    if (std::filesystem::is_directory(cachePath, ec)) {
        for (const auto& dirEntry : std::filesystem::directory_iterator(cachePath)) {
            if (!dirEntry.is_regular_file()) continue;
            std::string name = dirEntry.path().filename().string();
            if (name.size() < 6 || name.substr(name.size() - 6) != ".cache") continue;

            std::string fullPath = dirEntry.path().string();
            struct stat fileStat;
            if (stat(fullPath.c_str(), &fileStat) != 0) continue;

            CacheEntry e;
            e.filename = fullPath;
            e.size = fileStat.st_size;
            e.lastAccessTime = fileStat.st_mtime;
            e.hash = 0;
            m_entries[name] = e;
            m_currentSizeBytes += fileStat.st_size;
        }
    }

    m_initialized = true;
    m_shutdownRequested.store(false);
    m_workerThread = std::thread(&TextureCache::WorkerThreadFunc, this);

    struct sched_param param;
    param.sched_priority = 0;
    pthread_setschedparam(m_workerThread.native_handle(), SCHED_OTHER, &param); // (SCHED_NORMAL is the kernel's name: bionic has it, glibc not)

    SDL_Log("TextureCache initialized: %s %zu entries, %llu MB used\n",
           m_cacheDir.c_str(), m_entries.size(),
           static_cast<unsigned long long>(m_currentSizeBytes / (1024 * 1024)));
}

void TextureCache::Shutdown() {
    Flush();
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_shutdownRequested.store(true);
    }
    m_queueCV.notify_one();
    m_jobDoneCV.notify_all();

    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }

    {
        std::lock_guard<std::mutex> lock(m_indexMutex);
        m_entries.clear();
        m_currentSizeBytes = 0;
        m_initialized = false;
    }
    {
        std::lock_guard<std::mutex> lock(m_sourceMutex);
        m_sourceRecords.clear();
        m_sourceMissing.clear();
    }

    ClearRamCache();
}

void TextureCache::Flush() {
    while (m_pendingJobs.load(std::memory_order_relaxed) > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

std::string TextureCache::GetCachePath(uint64_t hash) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%016llx.cache", (unsigned long long)hash);
    return m_cacheDir + "/" + buf;
}

// (a folder of their own: Init's walk and the eviction see only the textures)
std::string TextureCache::GetSourcePath(uint64_t key) {
    char buf[48];
    snprintf(buf, sizeof(buf), "/source/%016llx.src", (unsigned long long)key);
    return m_cacheDir + buf;
}

bool TextureCache::TryGetSourceRecord(uint64_t key, void* record, size_t size) {
    if (record == nullptr || size == 0) return false;
    {
        std::lock_guard<std::mutex> lock(m_sourceMutex);
        auto it = m_sourceRecords.find(key);
        if (it != m_sourceRecords.end()) {
            if (it->second.size() != size) return false;
            memcpy(record, it->second.data(), size);
            return true;
        }
        if (m_sourceMissing.count(key)) return false;
    }

    std::string path;
    {
        std::lock_guard<std::mutex> lock(m_indexMutex);
        if (!m_initialized) return false;
        path = GetSourcePath(key);
    }

    std::vector<uint8_t> data(size);
    bool ok = false;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        SourceHeader header;
        ok = fread(&header, sizeof(header), 1, f) == 1 && memcmp(header.magic, SOURCE_MAGIC, 4) == 0 &&
             header.version == SOURCE_VERSION && header.key == key && header.size == size &&
             fread(data.data(), 1, size, f) == size;
        fclose(f);
    }

    std::lock_guard<std::mutex> lock(m_sourceMutex);
    if (!ok) {
        m_sourceMissing.insert(key);
        return false;
    }
    memcpy(record, data.data(), size);
    m_sourceRecords[key] = std::move(data);
    return true;
}

void TextureCache::SaveSourceRecordAsync(uint64_t key, const void* record, size_t size) {
    if (!m_initialized || record == nullptr || size == 0) return;
    const uint8_t* bytes = static_cast<const uint8_t*>(record);
    {
        std::lock_guard<std::mutex> lock(m_sourceMutex);
        auto it = m_sourceRecords.find(key);
        if (it != m_sourceRecords.end() && it->second.size() == size && memcmp(it->second.data(), bytes, size) == 0) {
            return;    // (on disk already)
        }
        m_sourceRecords[key].assign(bytes, bytes + size);
        m_sourceMissing.erase(key);
    }

    if (m_pendingJobs.load(std::memory_order_relaxed) >= m_maxQueueSize.load(std::memory_order_relaxed)) {
        return;    // (written the next time)
    }

    CacheWriteJob job;
    {
        std::lock_guard<std::mutex> lock(m_indexMutex);
        if (!m_initialized) return;
        job.cachePath = GetSourcePath(key);
    }
    job.tempPath = job.cachePath + ".tmp";
    job.hash = key;
    job.blobData = nullptr;
    job.blobSize = 0;
    job.width = job.height = job.mipCount = job.format = 0;
    job.timestamp = time(nullptr);
    job.record.assign(bytes, bytes + size);

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        if (m_shutdownRequested.load(std::memory_order_acquire)) return;
        m_jobQueue.push(std::move(job));
        m_pendingJobs.fetch_add(1, std::memory_order_release);
    }
    m_queueCV.notify_one();
}

bool TextureCache::ValidateCacheFile(const char* path, uint64_t expectedHash,
                                       int expectedWidth, int expectedHeight,
                                       int expectedFormat, int expectedMipCount) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;

    CacheHeader header;
    if (!file.read(reinterpret_cast<char*>(&header), sizeof(header))) {
        return false;
    }

    return (memcmp(header.magic, CACHE_MAGIC, 4) == 0 &&
            header.version == CACHE_VERSION &&
            header.hash == expectedHash &&
            (int)header.width == expectedWidth &&
            (int)header.height == expectedHeight &&
            (int)header.format == expectedFormat &&
            (int)header.mipCount == expectedMipCount);
}

bool TextureCache::TryGetCached(const char* textureName,
                                      const void* dxtData, size_t dxtSize,
                                      int width, int height, int format, int mipCount,
                                      std::vector<uint8_t>& outBuffer, size_t* outSize) {
    (void)textureName;
    const uint64_t hash = ComputeTextureHash(dxtData, dxtSize, width, height, format);
    return TryGetCached(hash, width, height, format, mipCount, outBuffer, outSize);
}

bool TextureCache::TryGetCached(uint64_t hash, int width, int height, int format, int mipCount,
                                      std::vector<uint8_t>& outBuffer, size_t* outSize) {
    std::string cachePath = GetCachePath(hash);
    std::string fileName = std::filesystem::path(cachePath).filename().string();

    {
        std::lock_guard<std::mutex> lock(m_indexMutex);
        if (!m_initialized) return false;

        auto it = m_entries.find(fileName);
        if (it == m_entries.end()) return false;

        it->second.lastAccessTime = time(nullptr);
    }


    if (!std::filesystem::exists(cachePath)) return false;

    if (!ValidateCacheFile(cachePath.c_str(), hash, width, height, format, mipCount)) {
        std::filesystem::remove(cachePath);
        std::lock_guard<std::mutex> lock(m_indexMutex);
        auto it = m_entries.find(fileName);
        if (it != m_entries.end()) {
            m_currentSizeBytes -= it->second.size;
            m_entries.erase(it);
        }
        return false;
    }

    std::ifstream file(cachePath, std::ios::binary);
    if (!file) return false;

    CacheHeader header;
    file.read(reinterpret_cast<char*>(&header), sizeof(header));
    if (!file) return false;

    // The size field is the file's: a file cut short or not ours does not get a buffer of whatever it says
    std::error_code sizeError;
    const uintmax_t fileSize = std::filesystem::file_size(cachePath, sizeError);
    if (sizeError || fileSize < sizeof(header) || fileSize - sizeof(header) != header.dataSize) {
        return false;
    }

    if (outBuffer.size() < header.dataSize) {
        outBuffer.resize(header.dataSize);
    }
    auto* buffer = reinterpret_cast<std::byte*>(outBuffer.data());
    if (!file.read(reinterpret_cast<char*>(buffer), header.dataSize)) {
        return false;
    }


    std::error_code ec;
    std::filesystem::last_write_time(cachePath, std::filesystem::file_time_type::clock::now(), ec);

    *outSize = header.dataSize;
    return true;
}

void TextureCache::SaveToCacheAsync(const char* textureName,
                                      const void* dxtData, size_t dxtSize,
                                      int width, int height, int format, int mipCount,
                                      const void* blobData, size_t blobSize) {
    (void)textureName;
    if (!m_initialized) return;
    const uint64_t hash = ComputeTextureHash(dxtData, dxtSize, width, height, format);
    SaveToCacheAsync(hash, width, height, format, mipCount, blobData, blobSize);
}

void TextureCache::SaveToCacheAsync(uint64_t hash, int width, int height, int format, int mipCount,
                                      const void* blobData, size_t blobSize) {
    if (!m_initialized) return;
    if (blobData == nullptr || blobSize == 0) return;

    if (m_pendingJobs.load(std::memory_order_relaxed) >= m_maxQueueSize.load(std::memory_order_relaxed)) {
        return;
    }

    std::string cachePath = GetCachePath(hash);
    std::string fileName = std::filesystem::path(cachePath).filename().string();

    {
        std::lock_guard<std::mutex> lock(m_indexMutex);
        if (m_entries.find(fileName) != m_entries.end()) return;
    }

    const size_t allocSize = BufferPool::AllocationSize(blobSize);
    {
        // The writer is faster than the compression, this only waits when the disk stalls. A texture
        // larger than the limit waits for an empty queue.
        std::unique_lock<std::mutex> lock(m_queueMutex);
        m_jobDoneCV.wait(lock, [&]() {
            return m_pendingBytes == 0 || m_pendingBytes + allocSize <= m_maxPendingBytes ||
                   m_shutdownRequested.load(std::memory_order_acquire);
        });
        if (m_shutdownRequested.load(std::memory_order_acquire)) return;
        m_pendingBytes += allocSize;
    }

    uint8_t* buffer = BufferPool::Instance().Acquire(blobSize);
    if (!buffer) {
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_pendingBytes -= allocSize;
        }
        m_jobDoneCV.notify_all();
        return;
    }
    memcpy(buffer, blobData, blobSize);

    CacheWriteJob job;
    job.cachePath = cachePath;
    job.tempPath = cachePath + ".tmp";
    job.hash = hash;
    job.width = width;
    job.height = height;
    job.mipCount = mipCount;
    job.format = format;
    job.timestamp = time(nullptr);
    job.blobData = buffer;
    job.blobSize = blobSize;

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_jobQueue.push(std::move(job));
        m_pendingJobs.fetch_add(1, std::memory_order_release);
    }
    m_queueCV.notify_one();
}

void TextureCache::WorkerThreadFunc() {
    while (true) {
        CacheWriteJob job;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueCV.wait(lock, [this]() {
                return !m_jobQueue.empty() || m_shutdownRequested.load(std::memory_order_acquire);
            });

            if (m_shutdownRequested.load(std::memory_order_acquire) && m_jobQueue.empty()) {
                break;
            }

            job = std::move(m_jobQueue.front());
            m_jobQueue.pop();
        }

        ProcessJob(job);

        if (job.record.empty()) {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_pendingBytes -= BufferPool::AllocationSize(job.blobSize);
        }
        m_jobDoneCV.notify_all();
        m_pendingJobs.fetch_sub(1, std::memory_order_release);
    }
}

void TextureCache::ProcessJob(const CacheWriteJob& job) {
    if (!job.record.empty()) {
        // a source record: not counted, never evicted (a few dozen bytes)
        std::ofstream recordFile(job.tempPath, std::ios::binary);
        if (!recordFile) return;
        SourceHeader header;
        memcpy(header.magic, SOURCE_MAGIC, 4);
        header.version = SOURCE_VERSION;
        header.key = job.hash;
        header.size = static_cast<uint32_t>(job.record.size());
        recordFile.write(reinterpret_cast<const char*>(&header), sizeof(header));
        recordFile.write(reinterpret_cast<const char*>(job.record.data()), job.record.size());
        recordFile.close();
        std::error_code ec;
        if (recordFile) std::filesystem::rename(job.tempPath, job.cachePath, ec);
        if (!recordFile || ec) std::filesystem::remove(job.tempPath, ec);
        return;
    }

    std::ofstream tempFile(job.tempPath, std::ios::binary);
    if (!tempFile) {
        BufferPool::Instance().Release(job.blobData, job.blobSize);
        return;
    }

    CacheHeader header;
    memcpy(header.magic, CACHE_MAGIC, 4);
    header.version = CACHE_VERSION;
    header.hash = job.hash;
    header.width = job.width;
    header.height = job.height;
    header.mipCount = job.mipCount;
    header.format = job.format;
    header.timestamp = job.timestamp;
    header.dataSize = (uint32_t)job.blobSize;

    tempFile.write(reinterpret_cast<const char*>(&header), sizeof(header));
    tempFile.write(reinterpret_cast<const char*>(job.blobData), job.blobSize);
    tempFile.close();

    // the copy is on disk or lost, either way it is not needed any more
    BufferPool::Instance().Release(job.blobData, job.blobSize);

    if (!tempFile) {
        std::error_code ec;
        std::filesystem::remove(job.tempPath, ec);
        return;
    }

    std::error_code ec;
    std::filesystem::rename(job.tempPath, job.cachePath, ec);
    if (ec) {
        std::filesystem::remove(job.tempPath, ec);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_indexMutex);
        std::string fileName = std::filesystem::path(job.cachePath).filename().string();
        CacheEntry entry;
        entry.filename = job.cachePath;
        entry.hash = job.hash;
        entry.size = sizeof(CacheHeader) + job.blobSize;
        entry.lastAccessTime = job.timestamp;

        // the same texture may have been queued twice before the first one was written
        auto it = m_entries.find(fileName);
        if (it != m_entries.end()) {
            m_currentSizeBytes -= it->second.size;
        }
        m_entries[fileName] = entry;
        m_currentSizeBytes += entry.size;

        EvictIfNeeded();
    }
}

void TextureCache::EvictIfNeeded() {
    if (m_currentSizeBytes <= m_maxSizeBytes) return;

    std::vector<std::pair<std::string, CacheEntry*>> sorted;
    sorted.reserve(m_entries.size());
    for (auto& kv : m_entries) {
        sorted.push_back({kv.first, &kv.second});
    }

    size_t toRemove = sorted.size() / 5;
    if (toRemove < 1) toRemove = 1;

    std::nth_element(sorted.begin(), sorted.begin() + toRemove, sorted.end(),
                     [](const auto& a, const auto& b) {
                         return a.second->lastAccessTime < b.second->lastAccessTime;
                     });

    for (size_t i = 0; i < toRemove && i < sorted.size(); ++i) {
        const std::string& name = sorted[i].first;
        CacheEntry* entry = sorted[i].second;

        std::error_code ec;
        std::filesystem::remove(entry->filename, ec);
        if (!ec) {
            m_currentSizeBytes -= entry->size;
            m_entries.erase(name);
        }
    }
}

bool TextureCache::TryGetFromRamCache(uint64_t hash, std::vector<uint8_t>& outBuffer, size_t* outSize) {
    size_t dataSize = 0;
    {
        std::lock_guard<std::mutex> lock(m_ramCacheMutex);
        auto it = m_ramCacheIndex.find(hash);
        if (it == m_ramCacheIndex.end()) return false;
        dataSize = it->second->blobSize;
    }

    if (outBuffer.size() < dataSize) {
        outBuffer.resize(dataSize);
    }
    uint8_t* buffer = outBuffer.data();
    if (!buffer) return false;

    {
        std::lock_guard<std::mutex> lock(m_ramCacheMutex);
        auto it = m_ramCacheIndex.find(hash);
        if (it == m_ramCacheIndex.end()) return false;

        auto& entry = *it->second;
        // evicted and cached again between the two locks, maybe larger
        if (entry.blobSize > outBuffer.size()) return false;
        dataSize = entry.blobSize;
        m_ramCacheList.splice(m_ramCacheList.begin(), m_ramCacheList, it->second);

        static thread_local uint64_t accessCounter = 0;
        if (++accessCounter % 128 == 0) {
            entry.lastAccessTime = std::chrono::steady_clock::now().time_since_epoch().count();
        }

        memcpy(buffer, entry.blobData, dataSize);
    }

    *outSize = dataSize;
    return true;
}

void TextureCache::SaveToRamCache(uint64_t hash, const void* blobData, size_t blobSize,
                                    uint32_t width, uint32_t height, uint32_t format) {
    if (blobData == nullptr || blobSize == 0) return;

    // One large texture must not push all the others out, it comes from the disk cache again.
    const size_t allocSize = BufferPool::AllocationSize(blobSize);
    if (allocSize > m_ramCacheMaxSize / 2) return;

    {
        std::lock_guard<std::mutex> lock(m_ramCacheMutex);
        if (m_ramCacheIndex.find(hash) != m_ramCacheIndex.end()) return;
    }

    uint8_t* buffer = BufferPool::Instance().Acquire(blobSize);
    if (!buffer) return;
    memcpy(buffer, blobData, blobSize);

    std::lock_guard<std::mutex> lock(m_ramCacheMutex);

    if (m_ramCacheIndex.find(hash) != m_ramCacheIndex.end()) {
        BufferPool::Instance().Release(buffer, blobSize);
        return;
    }

    m_ramCacheList.emplace_front();
    auto& entry = m_ramCacheList.front();

    entry.hash = hash;
    entry.blobData = buffer;
    entry.blobSize = blobSize;
    entry.width = width;
    entry.height = height;
    entry.format = format;
    entry.lastAccessTime = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    entry.size = allocSize;

    m_ramCacheIndex.emplace(hash, m_ramCacheList.begin());
    m_ramCacheCurrentSize += allocSize;

    EvictRamCacheIfNeeded();
}

void TextureCache::EvictRamCacheIfNeeded() {
    // Down to the limit: dropping a fifth of the entries once could leave it above after large ones.
    // The newest entry stays, SaveToRamCache keeps them below half the limit.
    while (m_ramCacheCurrentSize > m_ramCacheMaxSize && m_ramCacheList.size() > 1) {
        auto& oldest = m_ramCacheList.back();
        m_ramCacheCurrentSize -= oldest.size;
        m_ramCacheIndex.erase(oldest.hash);
        BufferPool::Instance().Release(oldest.blobData, oldest.blobSize);
        m_ramCacheList.pop_back();
    }
}

void TextureCache::ReleaseRamCacheEntriesLocked() {
    for (auto& entry : m_ramCacheList) {
        BufferPool::Instance().Release(entry.blobData, entry.blobSize);
    }
    m_ramCacheList.clear();
    m_ramCacheIndex.clear();
    m_ramCacheCurrentSize = 0;
}

void TextureCache::ClearRamCache() {
    {
        std::lock_guard<std::mutex> lock(m_ramCacheMutex);
        ReleaseRamCacheEntriesLocked();
    }
    // the pool kept what the entries released
    BufferPool::Instance().TrimFree();
}

size_t TextureCache::TryClearRamCache() {
    const size_t before = BufferPool::Instance().GetTotalAllocated();
    {
        std::unique_lock<std::mutex> lock(m_ramCacheMutex, std::try_to_lock);
        if (lock.owns_lock()) {
            ReleaseRamCacheEntriesLocked();
        }
    }
    BufferPool::Instance().TrimFree();
    const size_t after = BufferPool::Instance().GetTotalAllocated();
    return before > after ? before - after : 0;
}

void TextureCache::ForceEvictRamCache(float fraction) {
    std::lock_guard<std::mutex> lock(m_ramCacheMutex);

    size_t toRemove = static_cast<size_t>(m_ramCacheList.size() * fraction);
    if (toRemove < 1 && !m_ramCacheList.empty()) toRemove = 1;

    for (size_t i = 0; i < toRemove && !m_ramCacheList.empty(); ++i) {
        auto& oldest = m_ramCacheList.back();
        m_ramCacheCurrentSize -= oldest.size;
        m_ramCacheIndex.erase(oldest.hash);
        BufferPool::Instance().Release(oldest.blobData, oldest.blobSize);
        m_ramCacheList.pop_back();
    }
}

void ClearRamCache() {
    TextureCache::Instance().Flush();
    TextureCache::Instance().ClearRamCache();
}

