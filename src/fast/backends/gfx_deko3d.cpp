// Fast3D rendering backend on deko3d. See include/fast/backends/gfx_deko3d.h for the overview.
//
// Layout of this file:
//   1. small utilities (hash, debug callback, image tile-size fix)
//   2. GPU memory: linear rings (commands, uploads), an image heap with deferred frees, code heap
//   3. the shader compiler service (uam on its own thread with a big stack, DKSH cache on SD)
//   4. GfxRenderingAPIDeko3d::Impl: device, frames, textures, framebuffers, shaders, draws
//   5. the ImGui renderer
//   6. the GfxRenderingAPI entry points, forwarding to Impl
#ifdef __SWITCH__
#include "fast/backends/gfx_deko3d.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include <switch.h>
#include <unistd.h>
#include <imgui.h>
#include <prism/processor.h>
#include <spdlog/spdlog.h>
#include <uam_api.h>

#include "fast/backends/deko3d_gpu_shader.h"
#include "fast/interpreter.h"
#include "fast/lus_gbi.h"
#include "ship/core/Context.h"
#include "ship/config/ConsoleVariable.h"
#include "ship/resource/ResourceManager.h"
#include "ship/resource/factory/ShaderFactory.h"
#include "ship/resource/type/Shader.h"
#include "ship/port/switch/SwitchImpl.h"

namespace Fast {
namespace {

// ---------------------------------------------------------------------------------------------
// 1. Utilities
// ---------------------------------------------------------------------------------------------

constexpr uint32_t kDefaultFrameSlots = 2;
constexpr uint32_t kMaxFrameSlots = 3;
constexpr uint32_t kCmdMemSize = 4 * 1024 * 1024;
constexpr uint32_t kCmdMemExtraChunk = 1 * 1024 * 1024;
constexpr uint32_t kUploadRingSize = 48 * 1024 * 1024;
constexpr uint32_t kWideUploadRingSize = 64 * 1024 * 1024;
constexpr uint32_t kPreparedVertexAtlasSize = 16 * 1024 * 1024;
constexpr size_t kPreparedVertexAtlasEntries = 512;
constexpr size_t kPreparedVertexBoundaryLimit = 1024;
constexpr uint32_t kImageHeapBlockSize = 64 * 1024 * 1024;
constexpr uint32_t kCodeHeapSize = 32 * 1024 * 1024;
constexpr uint32_t kReadbackSize = 8 * 1024 * 1024;
constexpr uint32_t kMaxImageDescriptors = 8192;
enum class SamplerFilter : uint8_t { Nearest, Linear, MipNearest, MipMinLinear, MipLinear, Count };
constexpr uint32_t kImGuiSampler = 16 * static_cast<uint32_t>(SamplerFilter::Count);
constexpr uint32_t kNumSamplers = kImGuiSampler + 1;
constexpr uint32_t kSwapchainImages = 3;
// DKSH cache key: bump when the template conventions, uam or its patches change
constexpr const char* kShaderCacheTag = "lus-deko3d-gpu-v1/uam1.1.0-p7";

#include "fast/deko3d_gpu_templates.inc"

uint64_t Fnv1a64(const void* data, size_t len, uint64_t h = 0xcbf29ce484222325ULL) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

uint32_t AlignUp(uint32_t v, uint32_t a) {
    return (v + a - 1) & ~(a - 1);
}

struct HashPairU64 {
    size_t operator()(const std::pair<uint64_t, uint64_t>& p) const {
        return std::hash<uint64_t>{}(p.first * 0x9E3779B97F4A7C15ULL ^ p.second);
    }
};

void DkDebugCallback(void* userData, const char* context, DkResult result, const char* message) {
    // Release libdeko3d aborts on errors before calling us; the debug library calls us first.
    fprintf(stderr, "[deko3d] %s (result %d): %s\n", context ? context : "?", (int)result, message ? message : "");
    SPDLOG_CRITICAL("deko3d: {} (result {}): {}", context ? context : "?", (int)result, message ? message : "");
    spdlog::default_logger()->flush();
    if (result != DkResult_Success) {
        svcSleepThread(1000000000ULL); // let the log reach the SD card / host before deko3d aborts
    }
}

// deko3d 0.5.0 bug: for an image whose level 0 has 6-8 rows of 8-row GOBs, the layout and the
// descriptor disagree about the tile height. Force the shrunk tile size the hardware will use.
// (Workaround documented by the SwitchWakerHD port.)
void ImageTileSizeFix(DkImageLayoutMaker& m, uint32_t rows) {
    if (m.flags & (DkImageFlags_PitchLinear | DkImageFlags_CustomTileSize | DkImageFlags_UsageVideo)) {
        return;
    }
    if (m.type != DkImageType_2D) {
        return;
    }
    const uint32_t gobs = (rows + rows / 2 + 7) / 8;
    uint32_t tile = gobs >= 16 ? 4 : gobs >= 8 ? 3 : gobs >= 4 ? 2 : gobs >= 2 ? 1 : 0;
    uint32_t shrunk = tile;
    while (shrunk && (8u << (shrunk - 1)) >= rows) {
        shrunk--;
    }
    if (shrunk == tile) {
        return;
    }
    m.flags |= DkImageFlags_CustomTileSize;
    m.tileSize = (DkTileSize)shrunk;
}

// ---------------------------------------------------------------------------------------------
// 2. GPU memory
// ---------------------------------------------------------------------------------------------

struct MemRing {
    DkMemBlock block = nullptr;
    uint8_t* cpu = nullptr;
    DkGpuAddr gpu = 0;
    uint32_t size = 0;
    uint32_t offset = 0;

    void Create(DkDevice dev, uint32_t sz, uint32_t flags) {
        DkMemBlockMaker m;
        dkMemBlockMakerDefaults(&m, dev, AlignUp(sz, DK_MEMBLOCK_ALIGNMENT));
        m.flags = flags;
        block = dkMemBlockCreate(&m);
        cpu = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(block));
        gpu = dkMemBlockGetGpuAddr(block);
        size = sz;
        offset = 0;
    }
    void Destroy() {
        if (block) {
            dkMemBlockDestroy(block);
            block = nullptr;
        }
    }
    // Returns the offset, or UINT32_MAX when full
    uint32_t Alloc(uint32_t sz, uint32_t align) {
        uint32_t off = AlignUp(offset, align);
        if (off + sz > size) {
            return UINT32_MAX;
        }
        offset = off + sz;
        return off;
    }
};

// A draw may contain live packed data around a reusable body. The three spans
// describe the bytes explicitly, so neither path can read unfilled vertices.
struct VertexPacket {
    std::span<const std::byte> prefix, body, suffix;

    size_t Size() const {
        return prefix.size() + body.size() + suffix.size();
    }

    void CopyTo(uint8_t* destination) const {
        if (!prefix.empty()) {
            memcpy(destination, prefix.data(), prefix.size());
        }
        if (!body.empty()) {
            memcpy(destination + prefix.size(), body.data(), body.size());
        }
        if (!suffix.empty()) {
            memcpy(destination + prefix.size() + body.size(), suffix.data(), suffix.size());
        }
    }
};

class PreparedVertexAtlas {
  public:
    void Init(DkDevice device) {
        mMemory.Create(device, kPreparedVertexAtlasSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    }

    // Only called after all GPU submissions using this block have retired.
    void Destroy() {
        mPackets.clear();
        mMemory.Destroy();
    }

    bool FindOrInsert(const std::shared_ptr<const std::vector<float>>& owner, const VertexPacket& packet,
                      uint32_t stride, DkGpuAddr& gpu) {
        const size_t bytes = packet.Size();
        const size_t boundaryBytes = packet.prefix.size() + packet.suffix.size();
        if (!mMemory.block || packet.body.size() < boundaryBytes || boundaryBytes > kPreparedVertexBoundaryLimit) {
            return false;
        }

        const auto [first, end] = mPackets.equal_range(owner.get());
        size_t versions = 0;
        for (auto it = first; it != end; ++it, ++versions) {
            const auto& resident = it->second;
            if (resident.bytes == bytes && resident.prefixBytes == packet.prefix.size() && resident.stride == stride &&
                (packet.prefix.empty() ||
                 memcmp(resident.boundaries.data(), packet.prefix.data(), packet.prefix.size()) == 0) &&
                (packet.suffix.empty() || memcmp(resident.boundaries.data() + resident.prefixBytes,
                                                 packet.suffix.data(), packet.suffix.size()) == 0)) {
                gpu = mMemory.gpu + resident.offset;
                SPDLOG_DEBUG("deko3d: reused prepared vertex packet at {}, {} bytes", resident.offset, bytes);
                return true;
            }
        }
        if (versions >= 2 || mPackets.size() >= kPreparedVertexAtlasEntries || bytes > mMemory.size) {
            return false;
        }

        // Append in separate pages. Recorded and submitted draws can keep every
        // previous address, even across command-list splits and slot reuse.
        const uint32_t offset = mMemory.Alloc(static_cast<uint32_t>(bytes), DK_MEMBLOCK_ALIGNMENT);
        if (offset == UINT32_MAX) {
            return false;
        }
        Entry entry{ owner, offset, bytes, packet.prefix.size(), stride, {} };
        entry.boundaries.reserve(boundaryBytes);
        entry.boundaries.insert(entry.boundaries.end(), packet.prefix.begin(), packet.prefix.end());
        entry.boundaries.insert(entry.boundaries.end(), packet.suffix.begin(), packet.suffix.end());
        packet.CopyTo(mMemory.cpu + offset);
        mPackets.emplace(owner.get(), std::move(entry));
        gpu = mMemory.gpu + offset;
        SPDLOG_DEBUG("deko3d: cached prepared vertex packet at {}, {} bytes", offset, bytes);
        return true;
    }

  private:
    struct Entry {
        // Keeping the owner alive prevents pointer reuse from aliasing old GPU bytes.
        std::shared_ptr<const std::vector<float>> owner;
        uint32_t offset;
        size_t bytes;
        size_t prefixBytes;
        uint32_t stride;
        std::vector<std::byte> boundaries;
    };

    MemRing mMemory;
    std::unordered_multimap<const std::vector<float>*, Entry> mPackets;
};

struct ImageAlloc {
    int32_t block = -1;
    uint32_t offset = 0;
    uint32_t size = 0;
    bool Valid() const {
        return block >= 0;
    }
};

// First-fit sub-allocator over big image memory blocks.
struct ImageHeap {
    struct Block {
        DkMemBlock mem;
        std::vector<std::pair<uint32_t, uint32_t>> freeList; // offset, size (sorted by offset)
    };
    DkDevice dev = nullptr;
    std::vector<Block> blocks;

    ImageAlloc Alloc(uint32_t size, uint32_t align) {
        size = AlignUp(size, align);
        for (int32_t bi = 0; bi < (int32_t)blocks.size(); bi++) {
            auto& fl = blocks[bi].freeList;
            for (size_t i = 0; i < fl.size(); i++) {
                uint32_t start = AlignUp(fl[i].first, align);
                uint32_t pad = start - fl[i].first;
                if (fl[i].second >= pad + size) {
                    uint32_t end = start + size;
                    uint32_t freeEnd = fl[i].first + fl[i].second;
                    std::vector<std::pair<uint32_t, uint32_t>> repl;
                    if (pad) {
                        repl.push_back({ fl[i].first, pad });
                    }
                    if (freeEnd > end) {
                        repl.push_back({ end, freeEnd - end });
                    }
                    fl.erase(fl.begin() + i);
                    fl.insert(fl.begin() + i, repl.begin(), repl.end());
                    return { bi, start, size };
                }
            }
        }
        uint32_t blockSize = std::max(kImageHeapBlockSize, AlignUp(size, DK_MEMBLOCK_ALIGNMENT));
        DkMemBlockMaker m;
        dkMemBlockMakerDefaults(&m, dev, blockSize);
        m.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        Block b;
        b.mem = dkMemBlockCreate(&m);
        b.freeList.push_back({ size, blockSize - size });
        blocks.push_back(std::move(b));
        SPDLOG_INFO("deko3d: image heap grew to {} blocks", blocks.size());
        return { (int32_t)blocks.size() - 1, 0, size };
    }

    void Free(const ImageAlloc& a) {
        if (!a.Valid()) {
            return;
        }
        auto& fl = blocks[a.block].freeList;
        auto it = std::lower_bound(fl.begin(), fl.end(), std::make_pair(a.offset, 0u));
        it = fl.insert(it, { a.offset, a.size });
        // merge with next
        auto next = it + 1;
        if (next != fl.end() && it->first + it->second == next->first) {
            it->second += next->second;
            fl.erase(next);
        }
        // merge with previous
        if (it != fl.begin()) {
            auto prev = it - 1;
            if (prev->first + prev->second == it->first) {
                prev->second += it->second;
                fl.erase(it);
            }
        }
    }

    DkMemBlock Mem(const ImageAlloc& a) const {
        return blocks[a.block].mem;
    }
};

// ---------------------------------------------------------------------------------------------
// 3. Shader compiler service
// ---------------------------------------------------------------------------------------------

struct DkshHeader {
    uint32_t magic;
    uint32_t headerSize;
    uint32_t controlSize;
    uint32_t codeSize;
    uint32_t programOffset;
    uint32_t programCount;
};

// The single-stage UAM output contains one 64-byte program record.
// These are the fields needed to bounds-check its references into the code block.
struct DkshProgramPrefix {
    uint32_t type;
    uint32_t entryPoint;
    uint32_t registerCount;
    uint32_t constBufferOffset;
    uint32_t constBufferSize;
};

constexpr uint32_t kDkshMagic = 0x48534B44;
constexpr uint32_t kDkshProgramSize = 64;
constexpr uint32_t kDkshMaxCodeSize = kCodeHeapSize - DK_SHADER_CODE_UNUSABLE_SIZE;
constexpr uint32_t kDkshMaxFileSize = kDkshMaxCodeSize + DK_SHADER_CODE_ALIGNMENT;
static_assert(sizeof(DkshHeader) == 24 && sizeof(DkshProgramPrefix) == 20);

std::optional<DkshHeader> ParseDksh(std::span<const uint8_t> data, uam::Stage stage) {
    if (data.size() < sizeof(DkshHeader)) {
        return std::nullopt;
    }
    DkshHeader header;
    memcpy(&header, data.data(), sizeof(header));
    // UAM rounds its one header and program record to one aligned control block.
    if (header.magic != kDkshMagic || header.headerSize != sizeof(header) ||
        header.controlSize != DK_SHADER_CODE_ALIGNMENT || header.controlSize > data.size() || header.codeSize == 0 ||
        header.codeSize > kDkshMaxCodeSize || header.codeSize % DK_SHADER_CODE_ALIGNMENT != 0 ||
        header.codeSize != data.size() - header.controlSize || header.programCount != 1 ||
        header.programOffset < header.headerSize || header.programOffset % alignof(uint32_t) != 0 ||
        header.programOffset > header.controlSize - kDkshProgramSize) {
        return std::nullopt;
    }

    DkshProgramPrefix program;
    memcpy(&program, data.data() + header.programOffset, sizeof(program));
    const uint32_t expectedType = stage == uam::Stage::Vertex ? 0 : 1;
    // Graphics code needs an NVIDIA shader header (80 bytes) and at least one instruction.
    constexpr uint32_t minProgramSize = 80 + sizeof(uint64_t);
    if (program.type != expectedType || program.entryPoint >= header.codeSize || program.entryPoint % 16 != 0 ||
        minProgramSize > header.codeSize - program.entryPoint || program.registerCount < 4 ||
        program.registerCount > 255 || program.constBufferOffset > header.codeSize ||
        program.constBufferOffset % DK_SHADER_CODE_ALIGNMENT != 0 ||
        program.constBufferSize > header.codeSize - program.constBufferOffset) {
        return std::nullopt;
    }
    return header;
}

// An empty value represents an existing malformed file. An absent value means
// that opening or reading the entry failed; it must not be removed as invalid.
std::optional<std::vector<uint8_t>> ReadCachedDksh(const std::string& path, uam::Stage stage) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    const auto size = static_cast<std::streamoff>(stream.tellg());
    if (size < 0) {
        return std::nullopt;
    }
    if (size < static_cast<std::streamoff>(sizeof(DkshHeader)) || size > kDkshMaxFileSize) {
        return std::vector<uint8_t>{};
    }
    std::vector<uint8_t> data(static_cast<size_t>(size));
    stream.seekg(0);
    if (!stream.read(reinterpret_cast<char*>(data.data()), size)) {
        return std::nullopt;
    }
    if (!ParseDksh(data, stage)) {
        return std::vector<uint8_t>{};
    }
    return data;
}

bool InstallCachedDksh(const std::string& path, std::span<const uint8_t> data, uam::Stage stage) {
    if (!ParseDksh(data, stage)) {
        return false;
    }
    std::string temporary = path + ".tmp.XXXXXX";
    const int fd = mkstemp(temporary.data());
    if (fd < 0) {
        return false;
    }

    bool written = false;
    if (auto* stream = fdopen(fd, "wb")) {
        const bool complete = fwrite(data.data(), 1, data.size(), stream) == data.size();
        const bool closed = fclose(stream) == 0;
        written = complete && closed;
    } else {
        close(fd);
    }
    if (written) {
        if (rename(temporary.c_str(), path.c_str()) == 0) {
            return true;
        }
        // Horizon's filesystem can reject renames over an existing path.
        // Remove only a file we can read and positively reject. The completed
        // temporary still enters the cache through a same-directory rename.
        if (errno == EEXIST) {
            auto existing = ReadCachedDksh(path, stage);
            if (existing && !existing->empty()) {
                unlink(temporary.c_str());
                return true;
            }
            if (existing && unlink(path.c_str()) == 0 && rename(temporary.c_str(), path.c_str()) == 0) {
                return true;
            }
        }
    }

    unlink(temporary.c_str());
    return false;
}

// uam is not reentrant and recurses deeply (Mesa's GLSL front end, nv50_ir): it runs on one
// thread with an 8 MB stack. Callers block until their shader is ready; compiled shaders are
// cached on the SD card so each combiner is compiled once per install.
class ShaderCompiler {
  public:
    void Start() {
        mCacheDir = Ship::Context::GetPathRelativeToAppDirectory("cache/dksh");
        std::error_code ec;
        std::filesystem::create_directories(mCacheDir, ec);
        Result rc = threadCreate(&mThread, &ShaderCompiler::ThreadEntry, this, nullptr, 8 * 1024 * 1024, 0x3B, -2);
        if (R_FAILED(rc)) {
            SPDLOG_CRITICAL("deko3d: cannot create the shader compiler thread (0x{:x})", rc);
            return;
        }
        rc = threadStart(&mThread);
        if (R_FAILED(rc)) {
            threadClose(&mThread);
            SPDLOG_CRITICAL("deko3d: cannot start the shader compiler thread (0x{:x})", rc);
            return;
        }
        mStarted = true;
    }

    void Stop() {
        if (!mStarted) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mJob = Job::Stopping;
        }
        mCv.notify_all();
        threadWaitForExit(&mThread);
        threadClose(&mThread);
        mStarted = false;
    }

    // Returns the DKSH bytes for this stage and source, or an empty vector on failure.
    std::vector<uint8_t> Get(uam::Stage stage, const std::string& glsl) {
        const char stageTag = stage == uam::Stage::Vertex ? 'v' : 'f';
        uint64_t key = Fnv1a64(kShaderCacheTag, strlen(kShaderCacheTag));
        key = Fnv1a64(&stageTag, 1, key);
        key = Fnv1a64(glsl.data(), glsl.size(), key);
        char name[32];
        snprintf(name, sizeof(name), "%016llx.dksh", (unsigned long long)key);
        const std::string path = mCacheDir + "/" + name;

        if (auto cached = ReadCachedDksh(path, stage); cached && !cached->empty()) {
            return std::move(*cached);
        }

        if (!mStarted) {
            return {};
        }
        std::unique_lock<std::mutex> lock(mMutex);
        mJobStage = stage;
        mJobSource = &glsl;
        mJob = Job::Queued;
        mCv.notify_all();
        mCv.wait(lock, [this] { return mJob == Job::Done; });
        std::vector<uint8_t> result = std::move(mJobResult);
        mJob = Job::Idle;
        lock.unlock();

        if (result.empty()) {
            return {};
        }
        if (!ParseDksh(result, stage)) {
            SPDLOG_ERROR("deko3d: compiler returned malformed DKSH for {}", name);
            return {};
        }
        if (!InstallCachedDksh(path, result, stage)) {
            SPDLOG_WARN("deko3d: failed to install shader cache entry {}", name);
        }
        return result;
    }

  private:
    static void ThreadEntry(void* arg) {
        static_cast<ShaderCompiler*>(arg)->Run();
    }

    void Run() {
        uam::init(true);
        SPDLOG_INFO("deko3d: uam ready");
        while (true) {
            std::unique_lock<std::mutex> lock(mMutex);
            mCv.wait(lock, [this] { return mJob == Job::Queued || mJob == Job::Stopping; });
            if (mJob == Job::Stopping) {
                lock.unlock();
                uam::shutdown();
                return;
            }
            mJob = Job::Compiling;
            const uam::Stage stage = mJobStage;
            const std::string* src = mJobSource;
            lock.unlock();

            const uint64_t t0 = armGetSystemTick();
            uam::Result r = uam::compile(stage, src->c_str());
            const double ms = armTicksToNs(armGetSystemTick() - t0) / 1e6;
            if (!r.ok) {
                SPDLOG_ERROR("deko3d: shader compile failed ({} ms):\n{}\n--- source ---\n{}", ms, r.log, *src);
            } else {
                SPDLOG_INFO("deko3d: compiled {} shader in {:.1f} ms ({} bytes)",
                            stage == uam::Stage::Vertex ? "vertex" : "fragment", ms, r.dksh.size());
                if (!r.log.empty()) {
                    SPDLOG_WARN("deko3d: uam: {}", r.log);
                }
            }

            lock.lock();
            mJobResult = r.ok ? std::move(r.dksh) : std::vector<uint8_t>();
            mJob = Job::Done;
            mCv.notify_all();
        }
    }

    Thread mThread{};
    bool mStarted = false;
    std::string mCacheDir;
    std::mutex mMutex;
    std::condition_variable mCv;
    // The single job slot (one caller at a time: the render thread).
    //   Idle -> Queued (Get) -> Compiling (worker) -> Done (worker) -> Idle (Get takes the result)
    enum class Job : uint8_t { Idle, Queued, Compiling, Done, Stopping };
    Job mJob = Job::Idle;
    uam::Stage mJobStage = uam::Stage::Vertex;
    const std::string* mJobSource = nullptr;
    std::vector<uint8_t> mJobResult;
};

// ---------------------------------------------------------------------------------------------
// Resource records
// ---------------------------------------------------------------------------------------------

struct ShaderProgramDk {
    uint64_t id0 = 0, id1 = 0;
    uint8_t numInputs = 0;
    bool usedTextures[SHADER_MAX_TEXTURES] = {};
    DkShader vs{}, fs{};
    bool valid = false;
    DkVtxAttribState attribs[16] = {};
    uint32_t numAttribs = 0;
    uint32_t stride = 0;
    bool stale = false;
};

// A texture slot (index = texture id = image descriptor slot) goes through:
//   free (!allocated) -> allocated, no image -> hasImage (re-uploaded any number of times)
//   -> DeleteTexture: reset to free at once, but the id and the image memory only return to their
//      pools when the frame slot that may still use them comes round again (DeferredFree).
// isFramebuffer slots belong to a FramebufferDk and are never deleted through DeleteTexture.
struct TextureDk {
    bool allocated = false;
    bool hasImage = false;
    DkImage image{};
    ImageAlloc mem;
    uint32_t width = 0, height = 0;
    uint8_t sampler = 0;
    uint8_t mipLevels = 1;
    int filtering = FILTER_NONE;
    bool isFramebuffer = false;
    uint64_t lastUseSerial = 0; // barrier epoch in which a draw last sampled it
};

struct FramebufferDk {
    uint32_t width = 0, height = 0;
    bool invertY = false;
    bool hasDepth = false;
    DkImage color{};
    ImageAlloc colorMem;
    bool hasColor = false;
    DkImage depth{};
    ImageAlloc depthMem;
    bool hasDepthImage = false;
    uint32_t texId = 0; // texture slot that samples this framebuffer's colour
};

struct DeferredFree {
    ImageAlloc mem;
    uint32_t texId = 0; // texture slot to return to the free list (0 = none)
};

struct FrameSlot {
    DkMemBlock cmdMem = nullptr;
    struct CommandBlock {
        DkMemBlock memory;
        uint32_t size;
    };
    std::vector<CommandBlock> extraCmdMem;
    uint32_t extraCmdUsed = 0;
    MemRing upload;
    DkFence fence{};
    bool submitted = false;
    std::vector<DeferredFree> deferred;
};

// Where the renderer is in its frame cycle; decides where commands may go.
//   Idle:      between EndFrame and StartFrame. No command list is open and the previous frame
//              may still be running on the GPU: nothing may be recorded, texture uploads are
//              queued (pendingUploads) and descriptors are written straight to memory.
//   Recording: StartFrame..EndFrame, commands go to the frame slot's list.
//   Immediate: a read-back asked for while Idle, on its own small command list.
//   Idle -> Recording -> Idle;  Idle -> Immediate -> Idle
enum class FramePhase : uint8_t { Idle, Recording, Immediate };

// Barrier owed before the next draw. Ordered: a stronger request replaces a weaker one.
enum class Barrier : uint8_t { None, Fragments, Full };

// ImGui renderer resources. Failed is final: the shaders did not compile and will not next
// frame either, so the UI is skipped instead of retrying every frame.
enum class ImGuiState : uint8_t { Uninitialized, Ready, Failed };

constexpr const char* kImGuiVs = R"(#version 460
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUv;
layout(location = 2) in vec4 aColor;
layout(location = 0) out vec2 vUv;
layout(location = 1) out vec4 vColor;
layout(std140, binding = 0) uniform ImGuiParams { vec4 uScaleTranslate; };
void main() {
    vUv = aUv;
    vColor = aColor;
    gl_Position = vec4(aPos * uScaleTranslate.xy + uScaleTranslate.zw, 0.0, 1.0);
}
)";

constexpr const char* kImGuiFs = R"(#version 460
layout(location = 0) in vec2 vUv;
layout(location = 1) in vec4 vColor;
layout(location = 0) out vec4 outColor;
layout(binding = 0) uniform sampler2D uTex;
void main() {
    outColor = vColor * texture(uTex, vUv);
}
)";

} // namespace

// ---------------------------------------------------------------------------------------------
// 4. Impl
// ---------------------------------------------------------------------------------------------

struct GfxRenderingAPIDeko3d::Impl {
    Impl(GfxRenderingAPIDeko3d& renderer, std::shared_ptr<Ship::ConsoleVariable> consoleVariables,
         std::shared_ptr<Ship::ResourceManager> resourceManager)
        : api(renderer), cvars(std::move(consoleVariables)), resources(std::move(resourceManager)) {
    }

    GfxRenderingAPIDeko3d& api;
    std::shared_ptr<Ship::ConsoleVariable> cvars;
    std::shared_ptr<Ship::ResourceManager> resources;
    static inline thread_local Ship::ResourceManager* shaderResources = nullptr;

    DkDevice device = nullptr;
    DkQueue queue = nullptr;
    DkCmdBuf cmdbuf = nullptr;
    FrameSlot slots[kMaxFrameSlots];
    uint32_t frameSlotCount = kDefaultFrameSlots;
    bool fenceBeforePresent = false;
    bool stagingPrefixEnabled = false;
    bool stagingPrefixSubmitted = false;
    uint32_t frameIndex = 0; // monotonic
    FrameSlot* cur = nullptr;
    FramePhase phase = FramePhase::Idle;
    bool Recording() const {
        return phase == FramePhase::Recording;
    }

    // Uploads asked for between frames (ImGui windows load their images while building the UI,
    // before the renderer opens a frame): kept here and done at the start of the next frame.
    struct PendingUpload {
        uint32_t texId;
        uint32_t width, height;
        uint32_t mipLevel, totalLevels;
        std::vector<uint8_t> rgba;
    };
    std::vector<PendingUpload> pendingUploads;

    PreparedVertexAtlas preparedVertexAtlas;
    ImageHeap images;
    MemRing codeHeap;
    MemRing descMem; // image descriptors, then sampler descriptors
    DkGpuAddr imageDescAddr = 0;
    DkGpuAddr samplerDescAddr = 0;
    MemRing readback;
    DkMemBlock immCmdMem = nullptr; // command memory for read-backs outside a frame

    ShaderCompiler compiler;

    // swapchain / framebuffer 0
    DkSwapchain swapchain = nullptr;
    DkImage swapImages[kSwapchainImages]{};
    ImageAlloc swapMem[kSwapchainImages];
    int swapSlot = -1;
    uint32_t swapWidth = 0, swapHeight = 0;
    bool vsync = true;

    std::vector<FramebufferDk> fbs;
    int curFb = 0;

    std::vector<TextureDk> textures; // index = texture id = image descriptor slot
    std::vector<uint32_t> freeTexIds;
    int curTile = 0;
    uint32_t curTexIds[SHADER_MAX_TEXTURES] = {};

    std::unordered_map<std::pair<uint64_t, uint64_t>, ShaderProgramDk, HashPairU64> programs;
    ShaderProgramDk* curProg = nullptr;
    ShaderProgramDk* boundProg = nullptr;

    Deko3dGpu::FrameUniforms frameUniforms{};
    Deko3dGpu::DrawUniforms drawUniforms{};
    bool frameUniformsDirty = true;
    bool drawUniformsDirty = true;
    uint8_t uniformBindMask = 0;

    bool depthTest = false, depthMask = false, decal = false, strictDecal = false, useAlpha = false;
    int8_t boundDepthState = -1, boundBlend = -1;
    int boundRasterKey = -1;
    float boundSlopeBias = 0.0f;
    int vpX = 0, vpY = 0, vpW = 0, vpH = 0;
    int scX = 0, scY = 0, scW = 0, scH = 0;
    bool viewportDirty = true, scissorDirty = true;
    bool shadersDirty = true, texturesDirty = true;
    DkResHandle boundHandles[SHADER_MAX_TEXTURES] = {};
    bool shaderCodeDirty = false;
    // Copies (texture uploads) run on the copy engine and blits on the 2D engine: a Fragments
    // barrier only waits for 3D work, so their results need a Full barrier before sampling.
    Barrier pendingBarrier = Barrier::None;
    uint64_t barrierEpoch = 1;

    FilteringMode filterMode = FILTER_THREE_POINT;

    // ImGui
    ImGuiState imguiState = ImGuiState::Uninitialized;
    ShaderProgramDk imguiProg;
    uint32_t imguiFontTex = 0;

    // ------------------------------------------------------------------ setup

    void Init() {
        DkDeviceMaker dm;
        dkDeviceMakerDefaults(&dm);
        dm.cbDebug = DkDebugCallback;
        // OpenGL conventions for depth (clip z in -1..1). Window origin upper-left: see the header.
        dm.flags = DkDeviceFlags_DepthMinusOneToOne | DkDeviceFlags_OriginUpperLeft;
        device = dkDeviceCreate(&dm);

        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, device);
        qm.flags = DkQueueFlags_Graphics | DkQueueFlags_DisableZcull;
        queue = dkQueueCreate(&qm);

        DkCmdBufMaker cm;
        dkCmdBufMakerDefaults(&cm, device);
        cm.userData = this;
        cm.cbAddMem = &Impl::AddCmdMem;
        cmdbuf = dkCmdBufCreate(&cm);

        frameSlotCount =
            cvars->GetInteger("gSettings.Deko3d.ThreeFrameSlots", 0) != 0 ? kMaxFrameSlots : kDefaultFrameSlots;
        fenceBeforePresent = cvars->GetInteger("gSettings.Deko3d.FenceBeforePresent", 0) != 0;
        const bool wideStaging = cvars->GetInteger("gSettings.Deko3d.WideStaging", 0) != 0;
        stagingPrefixEnabled = wideStaging && cvars->GetInteger("gSettings.Deko3d.SubmitStagingPrefix", 0) != 0;
        const uint32_t stagingSize = wideStaging ? kWideUploadRingSize : kUploadRingSize;
        SPDLOG_INFO("deko3d: {} frame slots, {} MiB staging per slot, pre-present fence={}, staging prefix={}",
                    frameSlotCount, stagingSize >> 20, fenceBeforePresent, stagingPrefixEnabled);

        for (uint32_t index = 0; index < frameSlotCount; ++index) {
            auto& s = slots[index];
            DkMemBlockMaker m;
            dkMemBlockMakerDefaults(&m, device, kCmdMemSize);
            m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
            s.cmdMem = dkMemBlockCreate(&m);
            s.upload.Create(device, stagingSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        }

        if (cvars->GetInteger("gSettings.Deko3d.PreparedVertexAtlas", 0) != 0) {
            preparedVertexAtlas.Init(device);
        }

        images.dev = device;
        codeHeap.Create(device, kCodeHeapSize,
                        DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
        const uint32_t imgDescBytes = kMaxImageDescriptors * sizeof(DkImageDescriptor);
        const uint32_t smpDescBytes = kNumSamplers * sizeof(DkSamplerDescriptor);
        descMem.Create(device, imgDescBytes + smpDescBytes, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        imageDescAddr = descMem.gpu;
        samplerDescAddr = descMem.gpu + imgDescBytes;
        memset(descMem.cpu, 0, imgDescBytes + smpDescBytes);
        readback.Create(device, kReadbackSize, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuUncached);
        {
            DkMemBlockMaker m;
            dkMemBlockMakerDefaults(&m, device, 256 * 1024);
            m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
            immCmdMem = dkMemBlockCreate(&m);
        }

        // All sampler states Fast3D can ask for, written once
        auto* smp = reinterpret_cast<DkSamplerDescriptor*>(descMem.cpu + imgDescBytes);
        static const DkWrapMode wraps[4] = { DkWrapMode_Repeat, DkWrapMode_MirroredRepeat, DkWrapMode_ClampToEdge,
                                             DkWrapMode_MirrorClampToEdge };
        for (uint32_t i = 0; i < kImGuiSampler; i++) {
            DkSampler s;
            dkSamplerDefaults(&s);
            const auto filter = static_cast<SamplerFilter>(i / 16);
            const bool linear = filter == SamplerFilter::Linear || filter == SamplerFilter::MipLinear;
            s.magFilter = linear ? DkFilter_Linear : DkFilter_Nearest;
            s.minFilter = filter == SamplerFilter::MipMinLinear ? DkFilter_Linear : s.magFilter;
            s.mipFilter = filter >= SamplerFilter::MipNearest ? DkMipFilter_Nearest : DkMipFilter_None;
            s.wrapMode[0] = wraps[(i >> 2) & 3];
            s.wrapMode[1] = wraps[i & 3];
            s.wrapMode[2] = DkWrapMode_ClampToEdge;
            dkSamplerDescriptorInitialize(&smp[i], &s);
        }
        {
            DkSampler s;
            dkSamplerDefaults(&s);
            s.minFilter = s.magFilter = DkFilter_Linear;
            s.mipFilter = DkMipFilter_None;
            s.wrapMode[0] = s.wrapMode[1] = s.wrapMode[2] = DkWrapMode_ClampToEdge;
            dkSamplerDescriptorInitialize(&smp[kImGuiSampler], &s);
        }

        // id 0 is "no texture": a real (1x1) image so that a stray binding never reads a garbage
        // descriptor
        textures.resize(1);
        {
            DkImageLayoutMaker lm;
            dkImageLayoutMakerDefaults(&lm, device);
            lm.format = DkImageFormat_RGBA8_Unorm;
            lm.dimensions[0] = 1;
            lm.dimensions[1] = 1;
            DkImageLayout layout;
            dkImageLayoutInitialize(&layout, &lm);
            TextureDk& t0 = textures[0];
            t0.mem = images.Alloc((uint32_t)dkImageLayoutGetSize(&layout), dkImageLayoutGetAlignment(&layout));
            dkImageInitialize(&t0.image, &layout, images.Mem(t0.mem), t0.mem.offset);
            t0.width = t0.height = 1;
            WriteImageDescriptor(0, t0.image);
            pendingBarrier = Barrier::None;
        }
        fbs.resize(1); // framebuffer 0 = swapchain
        compiler.Start();
        SPDLOG_INFO("deko3d: renderer initialized");
    }

    void Shutdown() {
        compiler.Stop();
        if (!device) {
            return;
        }
        if (queue) {
            if (swapchain) {
                DestroySwapchain();
            } else {
                dkQueueWaitIdle(queue);
            }
        }
        if (cmdbuf) {
            dkCmdBufDestroy(cmdbuf);
        }
        if (queue) {
            dkQueueDestroy(queue);
        }
        for (auto& slot : slots) {
            for (const auto& block : slot.extraCmdMem) {
                dkMemBlockDestroy(block.memory);
            }
            if (slot.cmdMem) {
                dkMemBlockDestroy(slot.cmdMem);
            }
            slot.upload.Destroy();
        }
        if (immCmdMem) {
            dkMemBlockDestroy(immCmdMem);
        }
        for (const auto& block : images.blocks) {
            dkMemBlockDestroy(block.mem);
        }
        preparedVertexAtlas.Destroy();
        codeHeap.Destroy();
        descMem.Destroy();
        readback.Destroy();
        dkDeviceDestroy(device);
        device = nullptr;
    }

    static void AddCmdMem(void* userData, DkCmdBuf cb, size_t minReqSize) {
        auto* self = static_cast<Impl*>(userData);
        FrameSlot* s = self->cur;
        const uint32_t need =
            AlignUp(std::max<uint32_t>(kCmdMemExtraChunk, (uint32_t)minReqSize), DK_MEMBLOCK_ALIGNMENT);
        const size_t index = s->extraCmdUsed++;
        if (index == s->extraCmdMem.size() || s->extraCmdMem[index].size < need) {
            DkMemBlockMaker maker;
            dkMemBlockMakerDefaults(&maker, self->device, need);
            maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
            FrameSlot::CommandBlock block{ dkMemBlockCreate(&maker), need };
            if (index == s->extraCmdMem.size()) {
                s->extraCmdMem.push_back(block);
            } else {
                dkMemBlockDestroy(s->extraCmdMem[index].memory);
                s->extraCmdMem[index] = block;
            }
        }
        const auto& block = s->extraCmdMem[index];
        dkCmdBufAddMemory(cb, block.memory, 0, block.size);
    }

    void CheckQueue(const char* where) {
        if (dkQueueIsInErrorState(queue)) {
            SPDLOG_CRITICAL("deko3d: queue in error state before {}", where);
            spdlog::default_logger()->flush();
        }
    }

    // ------------------------------------------------------------------ swapchain

    void DestroySwapchain() {
        if (!swapchain) {
            return;
        }
        dkQueueWaitIdle(queue);
        dkSwapchainDestroy(swapchain);
        swapchain = nullptr;
        for (uint32_t i = 0; i < kSwapchainImages; i++) {
            images.Free(swapMem[i]);
            swapMem[i] = {};
        }
    }

    void CreateSwapchain(uint32_t w, uint32_t h) {
        DestroySwapchain();
        NWindow* win = nwindowGetDefault();
        nwindowSetDimensions(win, w, h);

        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, device);
        // No HwCompression: framebuffer 0 can be a blit source (CopyFramebuffer) for the 2D engine
        lm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = w;
        lm.dimensions[1] = h;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &lm);
        const uint32_t size = (uint32_t)dkImageLayoutGetSize(&layout);
        const uint32_t align = dkImageLayoutGetAlignment(&layout);
        DkImage const* ptrs[kSwapchainImages];
        for (uint32_t i = 0; i < kSwapchainImages; i++) {
            swapMem[i] = images.Alloc(size, align);
            dkImageInitialize(&swapImages[i], &layout, images.Mem(swapMem[i]), swapMem[i].offset);
            ptrs[i] = &swapImages[i];
        }
        DkSwapchainMaker sm;
        dkSwapchainMakerDefaults(&sm, device, win, ptrs, kSwapchainImages);
        swapchain = dkSwapchainCreate(&sm);
        dkSwapchainSetSwapInterval(swapchain, vsync ? 1 : 0);
        swapWidth = w;
        swapHeight = h;

        FramebufferDk& fb0 = fbs[0];
        fb0.width = w;
        fb0.height = h;
        fb0.invertY = false;
        if (fb0.hasDepthImage) {
            DeferFree({ fb0.depthMem, 0 });
            fb0.hasDepthImage = false;
        }
        CreateDepthImage(fb0, w, h);
        SPDLOG_INFO("deko3d: swapchain {}x{}", w, h);
    }

    // ------------------------------------------------------------------ frames

    void BeginCommands() {
        FrameSlot& s = *cur;
        dkCmdBufClear(cmdbuf);
        s.extraCmdUsed = 0;
        dkCmdBufAddMemory(cmdbuf, s.cmdMem, 0, kCmdMemSize);

        dkCmdBufBindImageDescriptorSet(cmdbuf, imageDescAddr, kMaxImageDescriptors);
        dkCmdBufBindSamplerDescriptorSet(cmdbuf, samplerDescAddr, kNumSamplers);

        DkRasterizerState rs;
        dkRasterizerStateDefaults(&rs);
        rs.depthClampEnable = 1;
        rs.cullMode = DkFace_None;
        dkCmdBufBindRasterizerState(cmdbuf, &rs);
        DkColorWriteState cws;
        dkColorWriteStateDefaults(&cws);
        dkCmdBufBindColorWriteState(cmdbuf, &cws);
        DkBlendState bs;
        dkBlendStateDefaults(&bs);
        dkBlendStateSetFactors(&bs, DkBlendFactor_SrcAlpha, DkBlendFactor_InvSrcAlpha, DkBlendFactor_SrcAlpha,
                               DkBlendFactor_InvSrcAlpha);
        dkCmdBufBindBlendState(cmdbuf, 0, &bs);
        dkCmdBufTiledCacheOp(cmdbuf, DkTiledCacheOp_Disable);

        MarkAllDirty();
        BindFramebufferTargets(curFb);
    }

    void MarkAllDirty() {
        shadersDirty = texturesDirty = viewportDirty = scissorDirty = true;
        uniformBindMask = 0;
        boundProg = nullptr;
        boundDepthState = boundBlend = -1;
        boundRasterKey = -1;
        memset(boundHandles, 0xFF, sizeof(boundHandles));
    }

    void StartFrame() {
        const uint32_t slotIdx = frameIndex % frameSlotCount;
        cur = &slots[slotIdx];
        if (cur->submitted) {
            dkFenceWait(&cur->fence, -1);
            cur->submitted = false;
        }
        ProcessDeferred(*cur);
        cur->upload.offset = 0;
        stagingPrefixSubmitted = false;

        const bool wantVsync = cvars->GetInteger(CVAR_VSYNC_ENABLED, 1) != 0;
        if (wantVsync != vsync && swapchain) {
            vsync = wantVsync;
            dkSwapchainSetSwapInterval(swapchain, vsync ? 1 : 0);
        }

        CheckQueue("acquire");
        swapSlot = dkQueueAcquireImage(queue, swapchain);
        fbs[0].color = swapImages[swapSlot];
        fbs[0].hasColor = true;

        frameUniforms.frameCount++;
        frameUniformsDirty = true;
        phase = FramePhase::Recording;
        curFb = 0;
        BeginCommands();

        if (!pendingUploads.empty()) {
            const uint32_t savedTile = curTile;
            const uint32_t savedTex = curTexIds[0];
            std::vector<PendingUpload> uploads;
            uploads.swap(pendingUploads);
            for (auto& u : uploads) {
                if (u.texId >= textures.size() || !textures[u.texId].allocated) {
                    continue; // deleted while its upload was waiting for a frame
                }
                curTile = 0;
                curTexIds[0] = u.texId;
                UploadTexture(u.rgba.data(), u.width, u.height, u.mipLevel, u.totalLevels);
            }
            curTile = savedTile;
            curTexIds[0] = savedTex;
        }
    }

    void EndFrame() {
        if (!Recording()) {
            return;
        }
        CheckQueue("submit");
        DkCmdList list = dkCmdBufFinishList(cmdbuf);
        dkQueueSubmitCommands(queue, list);
        // The swapchain manages image presentation separately from frame storage.
        if (fenceBeforePresent) {
            dkQueueSignalFence(queue, &cur->fence, true);
        }
        dkQueuePresentImage(queue, swapchain, swapSlot);
        if (!fenceBeforePresent) {
            dkQueueSignalFence(queue, &cur->fence, true);
        }
        dkQueueFlush(queue);
        cur->submitted = true;
        phase = FramePhase::Idle;
        frameIndex++;
    }

    // Submits what was recorded, waits for the GPU and starts a new command list on the same
    // slot (used for read-backs and when a ring runs out of space).
    void FlushAndWait() {
        if (!Recording()) {
            return;
        }
        CheckQueue("flush");
        DkCmdList list = dkCmdBufFinishList(cmdbuf);
        dkQueueSubmitCommands(queue, list);
        dkQueueFlush(queue);
        dkQueueWaitIdle(queue);
        cur->upload.offset = 0;
        BeginCommands();
    }

    // Read-backs: inside a frame they are recorded into the frame's commands (then flushed and
    // waited for); between frames (the game asks for pixel depth from its update) they get a
    // small command list of their own, after everything already submitted.
    void BeginReadback() {
        if (Recording()) {
            RequestBarrier();
            EmitPendingBarrier();
            return;
        }
        FrameSlot* s = cur ? cur : &slots[frameIndex % frameSlotCount];
        if (s->submitted) {
            // Immediate readback may borrow the slot's overflow command memory.
            dkFenceWait(&s->fence, -1);
            s->submitted = false;
        }
        cur = s;
        dkCmdBufClear(cmdbuf);
        s->extraCmdUsed = 0;
        dkCmdBufAddMemory(cmdbuf, immCmdMem, 0, 256 * 1024);
        phase = FramePhase::Immediate;
        dkCmdBufBarrier(cmdbuf, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    }

    void EndReadback() {
        if (Recording()) {
            FlushAndWait();
            return;
        }
        CheckQueue("readback");
        DkCmdList list = dkCmdBufFinishList(cmdbuf);
        dkQueueSubmitCommands(queue, list);
        dkQueueFlush(queue);
        dkQueueWaitIdle(queue);
        phase = FramePhase::Idle;
    }

    void MaybeSubmitStagingPrefix(uint32_t bytes, uint32_t alignment) {
        if (!stagingPrefixEnabled || !Recording() || stagingPrefixSubmitted) {
            return;
        }
        const auto& upload = cur->upload;
        const size_t end = size_t(AlignUp(upload.offset, alignment)) + bytes;
        if (end <= kUploadRingSize || end > upload.size) {
            return;
        }

        CheckQueue("staging prefix");
        // FinishList advances the recording cursor. The slot keeps both command
        // and upload memory live until its fence retires the entire frame.
        const DkCmdList list = dkCmdBufFinishList(cmdbuf);
        if (list) {
            stagingPrefixSubmitted = true;
            dkQueueSubmitCommands(queue, list);
            SPDLOG_DEBUG("deko3d: submitted staging prefix at {} bytes", end);
            dkQueueFlush(queue);
        }
    }

    uint32_t UploadAlloc(uint32_t size, uint32_t align, uint8_t** cpuOut, DkGpuAddr* gpuOut) {
        MaybeSubmitStagingPrefix(size, align);
        uint32_t off = cur->upload.Alloc(size, align);
        if (off == UINT32_MAX) {
            SPDLOG_WARN("deko3d: upload ring full ({} MiB), flushing", cur->upload.size >> 20);
            FlushAndWait();
            off = cur->upload.Alloc(size, align);
            if (off == UINT32_MAX) {
                SPDLOG_CRITICAL("deko3d: upload of {} bytes does not fit the ring", size);
                return UINT32_MAX;
            }
        }
        *cpuOut = cur->upload.cpu + off;
        *gpuOut = cur->upload.gpu + off;
        return off;
    }

    void DeferFree(const DeferredFree& d) {
        FrameSlot& s = cur ? *cur : slots[frameIndex % frameSlotCount];
        s.deferred.push_back(d);
    }

    void ProcessDeferred(FrameSlot& s) {
        for (auto& d : s.deferred) {
            images.Free(d.mem);
            if (d.texId) {
                freeTexIds.push_back(d.texId);
            }
        }
        s.deferred.clear();
    }

    // A barrier before the next draw: makes uploads/copies/descriptor writes and render-target
    // writes visible to texture sampling.
    void RequestBarrier() {
        pendingBarrier = std::max(pendingBarrier, Barrier::Fragments);
    }

    void RequestFullBarrier() {
        pendingBarrier = Barrier::Full;
    }

    // Outside a frame there is no command list to put the barrier in: it stays owed and goes
    // out before the first draw of the next frame.
    void EmitPendingBarrier() {
        if (pendingBarrier == Barrier::None || !Recording()) {
            return;
        }
        dkCmdBufBarrier(cmdbuf, pendingBarrier == Barrier::Full ? DkBarrier_Full : DkBarrier_Fragments,
                        DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache);
        pendingBarrier = Barrier::None;
        barrierEpoch++;
    }

    // ------------------------------------------------------------------ textures

    uint32_t AllocTexId() {
        uint32_t id;
        if (!freeTexIds.empty()) {
            id = freeTexIds.back();
            freeTexIds.pop_back();
        } else {
            id = (uint32_t)textures.size();
            if (id >= kMaxImageDescriptors) {
                SPDLOG_CRITICAL("deko3d: out of texture slots ({})", kMaxImageDescriptors);
                return 0;
            }
            textures.emplace_back();
        }
        textures[id] = TextureDk{};
        textures[id].allocated = true;
        return id;
    }

    void WriteImageDescriptor(uint32_t id, const DkImage& image) {
        DkImageView view;
        dkImageViewDefaults(&view, &image);
        DkImageDescriptor desc;
        dkImageDescriptorInitialize(&desc, &view, false, false);
        if (Recording()) {
            dkCmdBufPushData(cmdbuf, imageDescAddr + id * sizeof(DkImageDescriptor), &desc, sizeof(desc));
        } else {
            memcpy(descMem.cpu + id * sizeof(DkImageDescriptor), &desc, sizeof(desc));
        }
        RequestBarrier();
    }

    // Protect the descriptor and image before overwriting them. Epochs
    // describe recorded GPU ordering, not completion on the CPU.
    void GuardTextureWrite(TextureDk& texture) {
        if (!Recording()) {
            // A new descriptor has no queued readers. An existing descriptor
            // can still be sampled by submitted Fast3D or ImGui work, even
            // when a later barrier has already advanced the recording epoch.
            if (texture.hasImage) {
                dkQueueWaitIdle(queue);
                ++barrierEpoch;
            }
            return;
        }
        if (texture.lastUseSerial == barrierEpoch) {
            RequestBarrier();
            EmitPendingBarrier();
        }
    }

    void UploadTexture(const uint8_t* rgba, uint32_t w, uint32_t h, uint32_t level = 0, uint32_t totalLevels = 1) {
        const uint32_t id = curTexIds[curTile];
        if (!rgba || w == 0 || h == 0 || w > 16384 || h > 16384 || totalLevels == 0 || totalLevels > 15 ||
            level >= totalLevels || id == 0 || id >= textures.size() || !textures[id].allocated ||
            textures[id].isFramebuffer) {
            return;
        }
        if (level == 0 && totalLevels > static_cast<uint32_t>(std::bit_width(std::max(w, h)))) {
            SPDLOG_ERROR("deko3d: invalid mip chain ({}x{}, {} levels)", w, h, totalLevels);
            return;
        }
        const auto bytes = w * h * 4;
        if (bytes > slots[0].upload.size) {
            SPDLOG_ERROR("deko3d: texture upload exceeds the upload ring ({}x{})", w, h);
            return;
        }
        if (!Recording()) {
            pendingUploads.push_back({ id, w, h, level, totalLevels, std::vector<uint8_t>(rgba, rgba + bytes) });
            return;
        }

        TextureDk& t = textures[id];
        if (level != 0 && (!t.hasImage || t.mipLevels != totalLevels || w != std::max(t.width >> level, 1u) ||
                           h != std::max(t.height >> level, 1u))) {
            SPDLOG_ERROR("deko3d: invalid mip upload (texture {}, level {})", id, level);
            return;
        }

        uint8_t* cpu;
        DkGpuAddr gpu;
        if (UploadAlloc(bytes, 256, &cpu, &gpu) == UINT32_MAX) {
            return;
        }
        GuardTextureWrite(t);
        if (level == 0) {
            if (t.hasImage) {
                DeferFree({ t.mem, 0 });
            }
            DkImageLayoutMaker maker;
            dkImageLayoutMakerDefaults(&maker, device);
            maker.format = DkImageFormat_RGBA8_Unorm;
            maker.dimensions[0] = w;
            maker.dimensions[1] = h;
            maker.mipLevels = totalLevels;
            ImageTileSizeFix(maker, h);
            DkImageLayout layout;
            dkImageLayoutInitialize(&layout, &maker);
            t.mem =
                images.Alloc(static_cast<uint32_t>(dkImageLayoutGetSize(&layout)), dkImageLayoutGetAlignment(&layout));
            dkImageInitialize(&t.image, &layout, images.Mem(t.mem), t.mem.offset);
            t.hasImage = true;
            t.width = w;
            t.height = h;
            t.mipLevels = static_cast<uint8_t>(totalLevels);
            UpdateTextureSampler(t);
            WriteImageDescriptor(id, t.image);
        }
        memcpy(cpu, rgba, bytes);
        DkImageView view;
        dkImageViewDefaults(&view, &t.image);
        view.mipLevelOffset = static_cast<uint8_t>(level);
        view.mipLevelCount = 1;
        DkCopyBuf src = { gpu, 0, 0 };
        DkImageRect rect = { 0, 0, 0, w, h, 1 };
        dkCmdBufCopyBufferToImage(cmdbuf, &src, &view, &rect, 0);
        RequestFullBarrier();
        texturesDirty = true;
    }

    static uint8_t WrapIndex(uint32_t cm) {
        switch (cm & 3) {
            case G_TX_NOMIRROR | G_TX_WRAP:
                return 0;
            case G_TX_MIRROR | G_TX_WRAP:
                return 1;
            case G_TX_NOMIRROR | G_TX_CLAMP:
                return 2;
            default:
                return 3; // mirror + clamp
        }
    }

    static void UpdateTextureSampler(TextureDk& texture) {
        SamplerFilter filter;
        if (texture.mipLevels > 1) {
            switch (texture.filtering) {
                case FILTER_LINEAR:
                    filter = SamplerFilter::MipLinear;
                    break;
                case FILTER_THREE_POINT:
                    filter = SamplerFilter::MipMinLinear;
                    break;
                default:
                    filter = SamplerFilter::MipNearest;
                    break;
            }
        } else {
            filter = texture.filtering == FILTER_LINEAR ? SamplerFilter::Linear : SamplerFilter::Nearest;
        }
        texture.sampler = (texture.sampler & 15) | (static_cast<uint8_t>(filter) << 4);
    }

    void SetSamplerParameters(int tile, bool linear, uint32_t cms, uint32_t cmt) {
        const uint32_t id = curTexIds[tile];
        if (id == 0 || id >= textures.size()) {
            return;
        }
        TextureDk& texture = textures[id];
        texture.sampler = (WrapIndex(cms) << 2) | WrapIndex(cmt);
        texture.filtering = linear ? filterMode : FILTER_NONE;
        UpdateTextureSampler(texture);
        texturesDirty = true;
    }

    // ------------------------------------------------------------------ framebuffers

    void CreateDepthImage(FramebufferDk& fb, uint32_t w, uint32_t h) {
        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, device);
        lm.flags = DkImageFlags_UsageRender;
        lm.format = DkImageFormat_Z24S8;
        lm.dimensions[0] = w;
        lm.dimensions[1] = h;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &lm);
        fb.depthMem = images.Alloc((uint32_t)dkImageLayoutGetSize(&layout), dkImageLayoutGetAlignment(&layout));
        dkImageInitialize(&fb.depth, &layout, images.Mem(fb.depthMem), fb.depthMem.offset);
        fb.hasDepthImage = true;
    }

    int CreateFramebuffer() {
        FramebufferDk fb;
        fb.texId = AllocTexId();
        textures[fb.texId].isFramebuffer = true;
        fbs.push_back(fb);
        return (int)fbs.size() - 1;
    }

    void UpdateFramebufferParameters(int id, uint32_t w, uint32_t h, bool invertY, bool hasDepth) {
        w = std::max(w, 1u);
        h = std::max(h, 1u);
        if (id == 0) {
            // The screen size follows the operation mode, whatever size the caller remembers
            int dw, dh;
            Ship::Switch::GetDisplaySize(&dw, &dh);
            w = dw;
            h = dh;
            if (!swapchain || w != swapWidth || h != swapHeight) {
                if (Recording()) {
                    SPDLOG_WARN("deko3d: swapchain resize requested mid-frame; deferred");
                } else {
                    CreateSwapchain(w, h);
                }
            }
            fbs[0].invertY = invertY;
            return;
        }
        FramebufferDk& fb = fbs[id];
        const bool sizeChanged = fb.width != w || fb.height != h;
        if (sizeChanged || !fb.hasColor) {
            TextureDk& t = textures[fb.texId];
            GuardTextureWrite(t);
            if (fb.hasColor) {
                DeferFree({ fb.colorMem, 0 });
            }
            DkImageLayoutMaker lm;
            dkImageLayoutMakerDefaults(&lm, device);
            lm.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
            lm.format = DkImageFormat_RGBX8_Unorm; // like OpenGL's GL_RGB8: alpha reads as 1
            lm.dimensions[0] = w;
            lm.dimensions[1] = h;
            DkImageLayout layout;
            dkImageLayoutInitialize(&layout, &lm);
            fb.colorMem = images.Alloc((uint32_t)dkImageLayoutGetSize(&layout), dkImageLayoutGetAlignment(&layout));
            dkImageInitialize(&fb.color, &layout, images.Mem(fb.colorMem), fb.colorMem.offset);
            fb.hasColor = true;
            t.image = fb.color;
            t.hasImage = true;
            t.width = w;
            t.height = h;
            t.sampler = 16 | (2 << 2) | 2; // linear, clamp
            WriteImageDescriptor(fb.texId, fb.color);
        }
        if (hasDepth && (sizeChanged || !fb.hasDepthImage)) {
            if (fb.hasDepthImage) {
                DeferFree({ fb.depthMem, 0 });
                fb.hasDepthImage = false;
            }
            CreateDepthImage(fb, w, h);
        }
        fb.width = w;
        fb.height = h;
        fb.invertY = invertY;
        fb.hasDepth = hasDepth;
        if (id == curFb && Recording()) {
            BindFramebufferTargets(id);
        }
    }

    void BindFramebufferTargets(int id) {
        FramebufferDk& fb = fbs[id];
        if (!fb.hasColor) {
            return;
        }
        DkImageView colorView, depthView;
        dkImageViewDefaults(&colorView, &fb.color);
        const bool depth = fb.hasDepthImage && (id == 0 || fb.hasDepth);
        if (depth) {
            dkImageViewDefaults(&depthView, &fb.depth);
        }
        dkCmdBufBindRenderTarget(cmdbuf, &colorView, depth ? &depthView : nullptr);
        viewportDirty = scissorDirty = true;
    }

    void StartDrawToFramebuffer(int id, float noise) {
        if (noise != 0.0f && frameUniforms.noiseScale != 1.0f / noise) {
            frameUniforms.noiseScale = 1.0f / noise;
            frameUniformsDirty = true;
        }
        if (id != curFb) {
            // Render-target writes must land before anything samples or copies them
            RequestBarrier();
            EmitPendingBarrier();
        }
        curFb = id;
        if (Recording()) {
            BindFramebufferTargets(id);
        }
    }

    // OpenGL rectangle (origin bottom-left) -> deko3d rectangle (origin top-left) for the current
    // target. Offscreen targets keep OpenGL rows, so only framebuffer 0 needs flipping.
    void ToTargetRect(int fbId, int& x, int& y, int w, int h) const {
        if (fbId == 0) {
            y = (int)fbs[0].height - y - h;
        }
        (void)x;
        (void)w;
    }

    void ClearFramebuffer(bool color, bool depth) {
        if (!Recording()) {
            return;
        }
        const FramebufferDk& fb = fbs[curFb];
        DkScissor full = { 0, 0, fb.width, fb.height };
        dkCmdBufSetScissors(cmdbuf, 0, &full, 1);
        if (color) {
            dkCmdBufClearColorFloat(cmdbuf, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
        }
        if (depth && fb.hasDepthImage) {
            dkCmdBufClearDepthStencil(cmdbuf, true, 1.0f, 0, 0);
        }
        scissorDirty = true;
    }

    void ClearDepthRegion(int x, int y, int w, int h) {
        const FramebufferDk& fb = fbs[curFb];
        if (!Recording() || !fb.hasDepthImage) {
            return;
        }
        ToTargetRect(curFb, x, y, w, h);
        DkScissor sc = ClampScissor(fb, x, y, w, h);
        dkCmdBufSetScissors(cmdbuf, 0, &sc, 1);
        dkCmdBufClearDepthStencil(cmdbuf, true, 1.0f, 0, 0);
        scissorDirty = true;
    }

    static DkScissor ClampScissor(const FramebufferDk& fb, int x, int y, int w, int h) {
        int x0 = std::clamp(x, 0, (int)fb.width), y0 = std::clamp(y, 0, (int)fb.height);
        int x1 = std::clamp(x + w, 0, (int)fb.width), y1 = std::clamp(y + h, 0, (int)fb.height);
        return { (uint32_t)x0, (uint32_t)y0, (uint32_t)std::max(0, x1 - x0), (uint32_t)std::max(0, y1 - y0) };
    }

    // OpenGL window y (bottom-up) -> image row, for a framebuffer
    int GlYToRow(int fbId, int y) const {
        return fbId == 0 ? (int)fbs[0].height - y : y;
    }

    void CopyFramebuffer(int dstId, int srcId, int srcX0, int srcY0, int srcX1, int srcY1, int dstX0, int dstY0,
                         int dstX1, int dstY1) {
        if (!Recording() || dstId >= (int)fbs.size() || srcId >= (int)fbs.size()) {
            return;
        }
        const FramebufferDk& src = fbs[srcId];
        const FramebufferDk& dst = fbs[dstId];
        if (!src.hasColor || !dst.hasColor) {
            return;
        }
        // Same coordinate adjustments as the OpenGL backend, which works in OpenGL window space
        if (!src.invertY) {
            int temp = srcY1 - srcY0;
            srcY1 = src.height - srcY0;
            srcY0 = srcY1 - temp;
        }
        if (src.invertY != dst.invertY) {
            std::swap(srcY0, srcY1);
        }
        // OpenGL window space -> image rows
        srcY0 = GlYToRow(srcId, srcY0);
        srcY1 = GlYToRow(srcId, srcY1);
        dstY0 = GlYToRow(dstId, dstY0);
        dstY1 = GlYToRow(dstId, dstY1);

        uint32_t flags = DkBlitFlag_FilterNearest;
        const bool srcFlipX = srcX0 > srcX1, srcFlipY = srcY0 > srcY1;
        const bool dstFlipX = dstX0 > dstX1, dstFlipY = dstY0 > dstY1;
        if (srcFlipX != dstFlipX) {
            flags |= DkBlitFlag_FlipX;
        }
        if (srcFlipY != dstFlipY) {
            flags |= DkBlitFlag_FlipY;
        }
        auto norm = [](int a, int b, int limit, uint32_t& start, uint32_t& len) {
            int lo = std::clamp(std::min(a, b), 0, limit), hi = std::clamp(std::max(a, b), 0, limit);
            start = lo;
            len = hi - lo;
        };
        DkImageRect sr = { 0, 0, 0, 0, 0, 1 }, dr = { 0, 0, 0, 0, 0, 1 };
        norm(srcX0, srcX1, src.width, sr.x, sr.width);
        norm(srcY0, srcY1, src.height, sr.y, sr.height);
        norm(dstX0, dstX1, dst.width, dr.x, dr.width);
        norm(dstY0, dstY1, dst.height, dr.y, dr.height);
        if (!sr.width || !sr.height || !dr.width || !dr.height) {
            return;
        }
        RequestBarrier();
        EmitPendingBarrier();
        DkImageView sv, dv;
        dkImageViewDefaults(&sv, &src.color);
        dkImageViewDefaults(&dv, &dst.color);
        dkCmdBufBlitImage(cmdbuf, &sv, &sr, &dv, &dr, flags, 0);
        RequestFullBarrier();
    }

    void ReadFramebufferToCPU(int id, uint32_t w, uint32_t h, uint16_t* out) {
        if (id >= (int)fbs.size() || !fbs[id].hasColor) {
            return;
        }
        const FramebufferDk& fb = fbs[id];
        w = std::min(w, fb.width);
        h = std::min(h, fb.height);
        if (w * h * 4 > kReadbackSize) {
            return;
        }
        BeginReadback();
        DkImageView v;
        dkImageViewDefaults(&v, &fb.color);
        // OpenGL rows start at the bottom; offscreen images already use that order
        DkImageRect r = { 0, id == 0 ? fb.height - h : 0, 0, w, h, 1 };
        DkCopyBuf dst = { readback.gpu, 0, 0 };
        dkMemBlockFlushCpuCache(readback.block, 0, w * h * 4);
        dkCmdBufCopyImageToBuffer(cmdbuf, &v, &r, &dst, id == 0 ? DkBlitFlag_FlipY : 0);
        EndReadback();
        dkMemBlockFlushCpuCache(readback.block, 0, w * h * 4);
        const uint8_t* px = readback.cpu;
        for (uint32_t i = 0; i < w * h; i++) {
            uint8_t r8 = (px[i * 4 + 0] >> 3) & 0x1F;
            uint8_t g8 = (px[i * 4 + 1] >> 3) & 0x1F;
            uint8_t b8 = (px[i * 4 + 2] >> 3) & 0x1F;
            uint8_t a = px[i * 4 + 3] ? 1 : 0;
            out[i] = (r8 << 11) | (g8 << 6) | (b8 << 1) | a;
        }
    }

    std::unordered_map<std::pair<float, float>, uint16_t, hash_pair_ff>
    GetPixelDepth(int id, const std::set<std::pair<float, float>>& coords) {
        std::unordered_map<std::pair<float, float>, uint16_t, hash_pair_ff> res;
        if (id >= (int)fbs.size() || coords.empty()) {
            return res;
        }
        const FramebufferDk& fb = fbs[id];
        if (!fb.hasDepthImage) {
            // Nothing to read: answer "far" for every point, never an empty map (callers index it)
            for (const auto& c : coords) {
                res.emplace(c, (uint16_t)0xFFFC);
            }
            return res;
        }
        BeginReadback();
        DkImageView v;
        dkImageViewDefaults(&v, &fb.depth);
        size_t i = 0;
        for (const auto& c : coords) {
            if ((i + 1) * 4 > kReadbackSize) {
                break;
            }
            int x = (int)c.first;
            int y = (int)c.second;
            int glY = fb.invertY ? (int)fb.height - y : y; // as the OpenGL backend reads it
            int row = id == 0 ? (int)fb.height - 1 - glY : glY;
            x = std::clamp(x, 0, (int)fb.width - 1);
            row = std::clamp(row, 0, (int)fb.height - 1);
            DkImageRect r = { (uint32_t)x, (uint32_t)row, 0, 1, 1, 1 };
            DkCopyBuf dst = { readback.gpu + i * 4, 0, 0 };
            dkCmdBufCopyImageToBuffer(cmdbuf, &v, &r, &dst, 0);
            i++;
        }
        EndReadback();
        dkMemBlockFlushCpuCache(readback.block, 0, (uint32_t)(i * 4));
        const uint32_t* vals = reinterpret_cast<const uint32_t*>(readback.cpu);
        i = 0;
        for (const auto& c : coords) {
            if ((i + 1) * 4 > kReadbackSize) {
                break;
            }
            // Z24S8 is stored as depth << 8 | stencil, like GL_UNSIGNED_INT_24_8
            res.emplace(c, (uint16_t)((vals[i] >> 18) << 2));
            i++;
        }
        return res;
    }

    // ------------------------------------------------------------------ shaders

    static std::optional<std::string> IncludeLoader(const std::string& path) {
        if (path == "shaders/deko3d/include/common.glsli") {
            return kDefaultShaderCommon;
        }
        if (path == "shaders/deko3d/include/fast3d_vs.glsli") {
            return kDefaultShaderVertex;
        }
        if (path == "shaders/deko3d/include/palette.glsli") {
            return kDefaultShaderPalette;
        }
        if (!shaderResources) {
            return std::nullopt;
        }
        auto init = std::make_shared<Ship::ResourceInitData>();
        init->Type = static_cast<uint32_t>(Ship::ResourceType::Shader);
        init->ByteOrder = Ship::Endianness::Native;
        init->Format = RESOURCE_FORMAT_BINARY;
        auto resource = std::static_pointer_cast<Ship::Shader>(shaderResources->LoadResource(path, true, init));
        if (!resource) {
            return std::nullopt;
        }
        return *static_cast<std::string*>(resource->GetRawPointer());
    }

    std::string LoadTemplate(const CCFeatures& cc) {
        if (const char* custom = gfx_get_shader(cc.shader_id)) {
            std::string path = std::string(custom) + ".deko3d.glsl";
            if (auto source = IncludeLoader(path)) {
                return *source;
            }
            SPDLOG_WARN("deko3d: {} missing, using the default combiner", path);
        }
        return kDefaultShader;
    }

    bool LoadDksh(const std::vector<uint8_t>& dksh, uam::Stage stage, DkShader& out) {
        const auto header = ParseDksh(dksh, stage);
        if (!header) {
            SPDLOG_ERROR("deko3d: bad DKSH");
            return false;
        }
        const uint32_t off = AlignUp(codeHeap.offset, DK_SHADER_CODE_ALIGNMENT);
        if (off > kDkshMaxCodeSize || header->codeSize > kDkshMaxCodeSize - off) {
            SPDLOG_CRITICAL("deko3d: shader code heap full");
            return false;
        }
        codeHeap.offset = off + header->codeSize;
        memcpy(codeHeap.cpu + off, dksh.data() + header->controlSize, header->codeSize);
        DkShaderMaker sm;
        dkShaderMakerDefaults(&sm, codeHeap.block, off);
        sm.control = dksh.data();
        dkShaderInitialize(&out, &sm);
        shaderCodeDirty = true;
        return true;
    }

    ShaderProgramDk* CreateProgram(uint64_t id0, uint64_t id1) {
        CCFeatures cc;
        gfx_cc_get_features(id0, id1, &cc);

        // Prism accepts a plain include function. Bind the owning resource
        // manager only for the duration of these two template expansions.
        struct IncludeScope {
            Ship::ResourceManager* previous;
            ~IncludeScope() {
                shaderResources = previous;
            }
        } scope{ std::exchange(shaderResources, resources.get()) };
        const auto source = LoadTemplate(cc);
        const auto vsSrc = Deko3dGpu::BuildShader(cc, true, source, IncludeLoader, api.mSrgbMode);
        const auto fsSrc = Deko3dGpu::BuildShader(cc, false, source, IncludeLoader, api.mSrgbMode);

        ShaderProgramDk& prg = programs[std::make_pair(id0, id1)];
        prg.id0 = id0;
        prg.id1 = id1;
        prg.numInputs = cc.numInputs;
        prg.usedTextures[0] = cc.usedTextures[0];
        prg.usedTextures[1] = cc.usedTextures[1];
        prg.usedTextures[SHADER_FIRST_MASK_TEXTURE] = cc.used_masks[0];
        prg.usedTextures[SHADER_FIRST_MASK_TEXTURE + 1] = cc.used_masks[1];
        prg.usedTextures[SHADER_FIRST_REPLACEMENT_TEXTURE] = cc.used_blend[0];
        prg.usedTextures[SHADER_FIRST_REPLACEMENT_TEXTURE + 1] = cc.used_blend[1];
        prg.usedTextures[SHADER_PALETTE_TEXTURE] = cc.used_palette[0] || cc.used_palette[1];

        constexpr DkVtxAttribSize sizes[] = { DkVtxAttribSize_4x32, DkVtxAttribSize_1x32, DkVtxAttribSize_2x32,
                                              DkVtxAttribSize_3x32, DkVtxAttribSize_4x32 };
        const auto layout = Deko3dGpu::DescribeVertices(cc);
        prg.numAttribs = layout.components.size();
        prg.stride = layout.stride;
        for (uint32_t location = 0; location < prg.numAttribs; ++location) {
            const auto components = layout.components[location];
            auto& attribute = prg.attribs[location];
            attribute = {};
            attribute.isFixed = components == 0;
            attribute.offset = layout.offsets[location];
            attribute.size = sizes[components];
            attribute.type = DkVtxAttribType_Float;
        }

        const auto vsBin = compiler.Get(uam::Stage::Vertex, vsSrc);
        const auto fsBin = compiler.Get(uam::Stage::Fragment, fsSrc);
        prg.valid = !vsBin.empty() && !fsBin.empty() && LoadDksh(vsBin, uam::Stage::Vertex, prg.vs) &&
                    LoadDksh(fsBin, uam::Stage::Fragment, prg.fs);
        prg.stale = false;
        if (!prg.valid) {
            SPDLOG_ERROR("deko3d: shader {:016x}/{:016x} unavailable; its draws are skipped", id0, id1);
        }
        return &prg;
    }

    uint32_t TextureForSlot(int slot) const {
        const uint32_t id = curTexIds[slot];
        return id < textures.size() && textures[id].hasImage ? id : 0;
    }

    // ------------------------------------------------------------------ draws

    void FlushState() {
        if (shaderCodeDirty) {
            dkCmdBufBarrier(cmdbuf, DkBarrier_None, DkInvalidateFlags_Shader);
            shaderCodeDirty = false;
        }
        EmitPendingBarrier();

        if (shadersDirty || boundProg != curProg) {
            DkShader const* shaders[2] = { &curProg->vs, &curProg->fs };
            dkCmdBufBindShaders(cmdbuf, DkStageFlag_Vertex | DkStageFlag_Fragment, shaders, 2);
            dkCmdBufBindVtxAttribState(cmdbuf, curProg->attribs, curProg->numAttribs);
            DkVtxBufferState vbs = { curProg->stride, 0 };
            dkCmdBufBindVtxBufferState(cmdbuf, &vbs, 1);
            boundProg = curProg;
            shadersDirty = false;
            texturesDirty = true;
        }

        DkResHandle handles[SHADER_MAX_TEXTURES];
        for (int i = 0; i < SHADER_MAX_TEXTURES; i++) {
            const uint32_t id = TextureForSlot(i);
            auto& texture = textures[id];
            handles[i] = dkMakeTextureHandle(id, texture.sampler);
            if (curProg->usedTextures[i] && id != 0) {
                texture.lastUseSerial = barrierEpoch;
            }
        }
        if (texturesDirty || memcmp(handles, boundHandles, sizeof(handles)) != 0) {
            dkCmdBufBindTextures(cmdbuf, DkStage_Fragment, 0, handles, SHADER_MAX_TEXTURES);
            memcpy(boundHandles, handles, sizeof(handles));
            texturesDirty = false;
        }

        const FramebufferDk& fb = fbs[curFb];
        if (viewportDirty) {
            int x = vpX, y = vpY;
            ToTargetRect(curFb, x, y, vpW, vpH);
            DkViewport vp = { (float)x, (float)y, (float)vpW, (float)vpH, 0.0f, 1.0f };
            dkCmdBufSetViewports(cmdbuf, 0, &vp, 1);
            viewportDirty = false;
        }
        if (scissorDirty) {
            int x = scX, y = scY;
            ToTargetRect(curFb, x, y, scW, scH);
            DkScissor sc = ClampScissor(fb, x, y, scW, scH);
            dkCmdBufSetScissors(cmdbuf, 0, &sc, 1);
            scissorDirty = false;
        }

        const bool equal = decal && strictDecal;
        const auto depthState = static_cast<int8_t>(depthTest | (depthMask << 1) | (decal << 2) | (equal << 3));
        if (depthState != boundDepthState) {
            DkDepthStencilState ds;
            dkDepthStencilStateDefaults(&ds);
            if (depthTest || depthMask) {
                ds.depthTestEnable = 1;
                ds.depthWriteEnable = depthMask ? 1 : 0;
                ds.depthCompareOp = depthTest ? (equal   ? DkCompareOp_Equal
                                                 : decal ? DkCompareOp_Lequal
                                                         : DkCompareOp_Less)
                                              : DkCompareOp_Always;
            } else {
                ds.depthTestEnable = 0;
                ds.depthWriteEnable = 0;
            }
            dkCmdBufBindDepthStencilState(cmdbuf, &ds);
            boundDepthState = depthState;
        }
        const bool depthBias = decal && !strictDecal;
        float slopeBias = 0.0f;
        if (depthBias) {
            switch (cvars->GetInteger(CVAR_Z_FIGHTING_MODE, 0)) {
                case 1:
                    slopeBias = -static_cast<float>(fb.height) / 120.0f;
                    break;
                case 2:
                    slopeBias = -static_cast<float>(fb.height) / 100.0f;
                    break;
                default:
                    slopeBias = -2.0f;
                    break;
            }
        }
        const bool yFlipped = api.mTransformUniforms.y_scale[0] < 0.0f;
        const bool keepCCW = (api.mCurrentCullKeepSign > 0) == yFlipped;
        const auto cull = api.mCurrentCullKeepSign == 0 ? DkFace_None : (keepCCW ? DkFace_Back : DkFace_Front);
        const int rasterKey = static_cast<int>(cull) * 2 + depthBias;
        if (rasterKey != boundRasterKey || slopeBias != boundSlopeBias) {
            DkRasterizerState rs;
            dkRasterizerStateDefaults(&rs);
            rs.depthClampEnable = 1;
            rs.frontFace = DkFrontFace_CCW;
            rs.cullMode = cull;
            if (depthBias) {
                rs.depthBiasEnableMask = DkPolygonFlag_Fill;
                // glPolygonOffset(slopeBias, -2); Mesa's nvc0 doubles the units for the hardware
                dkCmdBufSetDepthBias(cmdbuf, -4.0f, 0.0f, slopeBias);
            }
            dkCmdBufBindRasterizerState(cmdbuf, &rs);
            boundRasterKey = rasterKey;
            boundSlopeBias = slopeBias;
        }
        if ((int8_t)useAlpha != boundBlend) {
            DkColorState cs;
            dkColorStateDefaults(&cs);
            dkColorStateSetBlendEnable(&cs, 0, useAlpha);
            dkCmdBufBindColorState(cmdbuf, &cs);
            boundBlend = useAlpha;
        }
    }

    void DrawTriangles(float* vbo, size_t lenFloats, size_t numTris) {
        if (!Recording() || !curProg || !curProg->valid || numTris == 0) {
            return;
        }
        if (lenFloats > UINT32_MAX / sizeof(float) || curProg->stride == 0 ||
            lenFloats * sizeof(float) / (curProg->stride * 3) != numTris ||
            (lenFloats * sizeof(float)) % (curProg->stride * 3) != 0) {
            SPDLOG_ERROR("deko3d: invalid vertex layout for shader {:016x}/{:016x}", curProg->id0, curProg->id1);
            return;
        }
        DrawPackedTriangles({ {}, std::as_bytes(std::span<const float>(vbo, lenFloats)), {} }, numTris, nullptr);
    }

    void DrawPreparedTriangles(const std::shared_ptr<const std::vector<float>>& owner, std::span<const float> prefix,
                               std::span<const float> suffix) {
        if (!Recording() || !curProg || !curProg->valid || !owner || owner->empty()) {
            return;
        }

        const VertexPacket packet{ std::as_bytes(prefix), std::as_bytes(std::span<const float>(*owner)),
                                   std::as_bytes(suffix) };
        const size_t bytes = packet.Size();
        const size_t triangleBytes = size_t(curProg->stride) * 3;
        if (triangleBytes == 0 || bytes % triangleBytes != 0 || bytes > UINT32_MAX) {
            SPDLOG_ERROR("deko3d: invalid prepared vertex layout");
            return;
        }
        DrawPackedTriangles(packet, bytes / triangleBytes, &owner);
    }

    void DrawPackedTriangles(const VertexPacket& vertices, size_t numTris,
                             const std::shared_ptr<const std::vector<float>>* prepared) {
        if (drawUniforms.primDepth != api.mCurrentPrimDepth || drawUniforms.maxLod != api.mCurrentMaxLod) {
            drawUniforms.primDepth = api.mCurrentPrimDepth;
            drawUniforms.maxLod = api.mCurrentMaxLod;
            drawUniformsDirty = true;
        }
        if (api.mCombinerUniformsDirty) {
            drawUniforms.combiner = api.mCombinerUniforms;
            drawUniformsDirty = true;
        }
        for (int slot = 0; slot < SHADER_MAX_TEXTURES; ++slot) {
            const int filtering = textures[TextureForSlot(slot)].filtering;
            if (drawUniforms.textureFiltering[slot] != filtering) {
                drawUniforms.textureFiltering[slot] = filtering;
                drawUniformsDirty = true;
            }
        }

        struct UniformUpload {
            const void* data;
            uint32_t size;
            bool dirty;
        };
        const std::array<UniformUpload, 4> uniforms{ {
            { &frameUniforms, sizeof(frameUniforms), frameUniformsDirty },
            { &drawUniforms, sizeof(drawUniforms), drawUniformsDirty },
            { &api.mLightingUniforms, sizeof(api.mLightingUniforms), api.mLightingUniformsDirty },
            { &api.mTransformUniforms, sizeof(api.mTransformUniforms), api.mTransformUniformsDirty },
        } };
        static_assert(Deko3dGpu::FrameBinding == 0 && Deko3dGpu::DrawBinding == 1 && Deko3dGpu::LightBinding == 2 &&
                      Deko3dGpu::TransformBinding == 3);

        DkGpuAddr vertexGpu;
        const bool resident =
            prepared && preparedVertexAtlas.FindOrInsert(*prepared, vertices, curProg->stride, vertexGpu);
        const size_t vertexBytes = resident ? 0 : vertices.Size();
        if (vertexBytes > cur->upload.size) {
            SPDLOG_ERROR("deko3d: vertex packet exceeds the upload ring ({} bytes)", vertexBytes);
            return;
        }
        // Plan only dirty/unbound uniforms and vertices. If the previous
        // commands must retire before this draw, plan again from the reset
        // binding state before writing data or encoding any draw commands.
        auto uniformBytes = [&] {
            uint32_t bytes = 0;
            for (unsigned binding = 0; binding < uniforms.size(); ++binding) {
                const auto& upload = uniforms[binding];
                if (upload.dirty || !(uniformBindMask & (1u << binding))) {
                    bytes += AlignUp(upload.size, DK_UNIFORM_BUF_ALIGNMENT);
                }
            }
            return bytes;
        };
        auto packetFits = [&](uint32_t uniformSize) {
            const size_t bytes = uniformSize + vertexBytes;
            const uint32_t alignment = uniformSize ? DK_UNIFORM_BUF_ALIGNMENT : 16;
            return bytes == 0 || size_t(AlignUp(cur->upload.offset, alignment)) + bytes <= cur->upload.size;
        };
        uint32_t uniformSize = uniformBytes();
        if (!packetFits(uniformSize)) {
            FlushAndWait();
            uniformSize = uniformBytes();
        }
        if (!packetFits(uniformSize)) {
            SPDLOG_ERROR("deko3d: combined draw exceeds the upload ring ({} bytes)", uniformSize + vertexBytes);
            return;
        }

        uint8_t* cpu = nullptr;
        DkGpuAddr gpu = 0;
        const size_t bytes = uniformSize + vertexBytes;
        const uint32_t alignment = uniformSize ? DK_UNIFORM_BUF_ALIGNMENT : 16;
        if (bytes && UploadAlloc(static_cast<uint32_t>(bytes), alignment, &cpu, &gpu) == UINT32_MAX) {
            return;
        }
        if (!resident) {
            vertices.CopyTo(cpu + uniformSize);
            vertexGpu = gpu + uniformSize;
        }

        FlushState();
        uint32_t offset = 0;
        for (unsigned binding = 0; binding < uniforms.size(); ++binding) {
            const auto& upload = uniforms[binding];
            const unsigned bit = 1u << binding;
            if (upload.dirty || !(uniformBindMask & bit)) {
                const uint32_t padded = AlignUp(upload.size, DK_UNIFORM_BUF_ALIGNMENT);
                memcpy(cpu + offset, upload.data, upload.size);
                dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Vertex, binding, gpu + offset, padded);
                dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Fragment, binding, gpu + offset, padded);
                offset += padded;
                uniformBindMask |= bit;
            }
        }
        frameUniformsDirty = drawUniformsDirty = false;
        api.mCombinerUniformsDirty = api.mLightingUniformsDirty = api.mTransformUniformsDirty = false;
        dkCmdBufBindVtxBuffer(cmdbuf, 0, vertexGpu, static_cast<uint32_t>(vertices.Size()));
        dkCmdBufDraw(cmdbuf, DkPrimitive_Triangles, static_cast<uint32_t>(numTris) * 3, 1, 0, 0);
    }

    // ------------------------------------------------------------------ ImGui

    void ImGuiSetup() {
        auto vsBin = compiler.Get(uam::Stage::Vertex, kImGuiVs);
        auto fsBin = compiler.Get(uam::Stage::Fragment, kImGuiFs);
        imguiProg.valid = !vsBin.empty() && !fsBin.empty() && LoadDksh(vsBin, uam::Stage::Vertex, imguiProg.vs) &&
                          LoadDksh(fsBin, uam::Stage::Fragment, imguiProg.fs);
        imguiProg.numAttribs = 3;
        imguiProg.attribs[0] =
            DkVtxAttribState{ 0, 0, offsetof(ImDrawVert, pos), DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0 };
        imguiProg.attribs[1] =
            DkVtxAttribState{ 0, 0, offsetof(ImDrawVert, uv), DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0 };
        imguiProg.attribs[2] =
            DkVtxAttribState{ 0, 0, offsetof(ImDrawVert, col), DkVtxAttribSize_4x8, DkVtxAttribType_Unorm, 0 };
        imguiProg.stride = sizeof(ImDrawVert);

        // Font atlas
        ImGuiIO& io = ImGui::GetIO();
        unsigned char* pixels;
        int w, h;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
        imguiFontTex = AllocTexId();
        uint32_t savedTile = curTile, savedTex = curTexIds[0];
        curTile = 0;
        curTexIds[0] = imguiFontTex;
        UploadTexture(pixels, w, h);
        curTile = savedTile;
        curTexIds[0] = savedTex;
        io.Fonts->SetTexID(reinterpret_cast<ImTextureID>((uintptr_t)imguiFontTex));
        imguiState = imguiProg.valid ? ImGuiState::Ready : ImGuiState::Failed;
        if (imguiState == ImGuiState::Failed) {
            SPDLOG_CRITICAL("deko3d: ImGui shaders failed to compile; menus and popups will not be drawn");
        }
    }

    void ImGuiRender(ImDrawData* dd) {
        if (!Recording()) {
            return;
        }
        if (imguiState == ImGuiState::Uninitialized) {
            ImGuiSetup();
        }
        if (imguiState != ImGuiState::Ready) {
            return;
        }
        if (ImGui::GetIO().Fonts->TexID == (ImTextureID)0) {
            // The font atlas was rebuilt (e.g. a font size change): upload it again
            ImGuiIO& io = ImGui::GetIO();
            unsigned char* pixels;
            int w, h;
            io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
            uint32_t savedTile = curTile, savedTex = curTexIds[0];
            curTile = 0;
            curTexIds[0] = imguiFontTex;
            UploadTexture(pixels, w, h);
            curTile = savedTile;
            curTexIds[0] = savedTex;
            io.Fonts->SetTexID(reinterpret_cast<ImTextureID>((uintptr_t)imguiFontTex));
        }
        const int fbW = (int)(dd->DisplaySize.x * dd->FramebufferScale.x);
        const int fbH = (int)(dd->DisplaySize.y * dd->FramebufferScale.y);
        if (fbW <= 0 || fbH <= 0 || dd->CmdListsCount == 0) {
            return;
        }
        if (curFb != 0) {
            StartDrawToFramebuffer(0, 0.0f);
        }
        // Reserve all data for this draw together. A ring rollover between
        // allocations would lose the earlier reservations and their bindings.
        const auto vtxBytes = size_t(dd->TotalVtxCount) * sizeof(ImDrawVert);
        const auto idxBytes = size_t(dd->TotalIdxCount) * sizeof(ImDrawIdx);
        constexpr uint32_t vtxOffset = DK_UNIFORM_BUF_ALIGNMENT;
        if (vtxBytes > cur->upload.size || idxBytes > cur->upload.size) {
            return;
        }
        const uint32_t idxOffset = AlignUp(vtxOffset + static_cast<uint32_t>(vtxBytes), 16);
        const size_t packetBytes = idxOffset + idxBytes;
        if (packetBytes > cur->upload.size) {
            return;
        }
        uint8_t* cpu;
        DkGpuAddr gpu;
        if (UploadAlloc(static_cast<uint32_t>(packetBytes), DK_UNIFORM_BUF_ALIGNMENT, &cpu, &gpu) == UINT32_MAX) {
            return;
        }

        // UploadAlloc can start a fresh command list. Emit barriers and bind
        // state only after the ring reservation has succeeded.
        EmitPendingBarrier();
        if (shaderCodeDirty) {
            dkCmdBufBarrier(cmdbuf, DkBarrier_None, DkInvalidateFlags_Shader);
            shaderCodeDirty = false;
        }

        uint8_t* vertices = cpu + vtxOffset;
        uint8_t* indices = cpu + idxOffset;
        for (int n = 0; n < dd->CmdListsCount; n++) {
            const ImDrawList* list = dd->CmdLists[n];
            const size_t vertexBytes = list->VtxBuffer.Size * sizeof(ImDrawVert);
            const size_t indexBytes = list->IdxBuffer.Size * sizeof(ImDrawIdx);
            if (vertexBytes != 0) {
                memcpy(vertices, list->VtxBuffer.Data, vertexBytes);
            }
            if (indexBytes != 0) {
                memcpy(indices, list->IdxBuffer.Data, indexBytes);
            }
            vertices += vertexBytes;
            indices += indexBytes;
        }

        // ImGui pixels (y down) -> clip space (y up on deko3d)
        const float L = dd->DisplayPos.x, T = dd->DisplayPos.y;
        const float R = L + dd->DisplaySize.x, B = T + dd->DisplaySize.y;
        float st[4] = { 2.0f / (R - L), -2.0f / (B - T), -(R + L) / (R - L), (B + T) / (B - T) };
        memcpy(cpu, st, sizeof(st));
        dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Vertex, 0, gpu, DK_UNIFORM_BUF_ALIGNMENT);

        DkShader const* shaders[2] = { &imguiProg.vs, &imguiProg.fs };
        dkCmdBufBindShaders(cmdbuf, DkStageFlag_Vertex | DkStageFlag_Fragment, shaders, 2);
        dkCmdBufBindVtxAttribState(cmdbuf, imguiProg.attribs, imguiProg.numAttribs);
        DkVtxBufferState vbs = { imguiProg.stride, 0 };
        dkCmdBufBindVtxBufferState(cmdbuf, &vbs, 1);
        dkCmdBufBindVtxBuffer(cmdbuf, 0, gpu + vtxOffset, vtxBytes);
        dkCmdBufBindIdxBuffer(cmdbuf, sizeof(ImDrawIdx) == 2 ? DkIdxFormat_Uint16 : DkIdxFormat_Uint32,
                              gpu + idxOffset);

        DkRasterizerState rs;
        dkRasterizerStateDefaults(&rs);
        rs.cullMode = DkFace_None;
        dkCmdBufBindRasterizerState(cmdbuf, &rs);
        DkDepthStencilState ds;
        dkDepthStencilStateDefaults(&ds);
        ds.depthTestEnable = 0;
        ds.depthWriteEnable = 0;
        dkCmdBufBindDepthStencilState(cmdbuf, &ds);
        DkColorState cs;
        dkColorStateDefaults(&cs);
        dkColorStateSetBlendEnable(&cs, 0, true);
        dkCmdBufBindColorState(cmdbuf, &cs);
        DkViewport vp = { 0.0f, 0.0f, (float)fbs[0].width, (float)fbs[0].height, 0.0f, 1.0f };
        dkCmdBufSetViewports(cmdbuf, 0, &vp, 1);

        const ImVec2 clipOff = dd->DisplayPos;
        const ImVec2 clipScale = dd->FramebufferScale;
        uint32_t vtxBase = 0, idxBase = 0;
        DkResHandle lastHandle = 0xFFFFFFFF;
        for (int n = 0; n < dd->CmdListsCount; n++) {
            const ImDrawList* cl = dd->CmdLists[n];
            for (int c = 0; c < cl->CmdBuffer.Size; c++) {
                const ImDrawCmd* cmd = &cl->CmdBuffer[c];
                if (cmd->UserCallback != nullptr) {
                    if (cmd->UserCallback != ImDrawCallback_ResetRenderState) {
                        cmd->UserCallback(cl, cmd);
                    }
                    continue;
                }
                ImVec2 cmin((cmd->ClipRect.x - clipOff.x) * clipScale.x, (cmd->ClipRect.y - clipOff.y) * clipScale.y);
                ImVec2 cmax((cmd->ClipRect.z - clipOff.x) * clipScale.x, (cmd->ClipRect.w - clipOff.y) * clipScale.y);
                cmin.x = std::max(cmin.x, 0.0f);
                cmin.y = std::max(cmin.y, 0.0f);
                cmax.x = std::min(cmax.x, (float)fbs[0].width);
                cmax.y = std::min(cmax.y, (float)fbs[0].height);
                if (cmax.x <= cmin.x || cmax.y <= cmin.y) {
                    continue;
                }
                DkScissor sc = { (uint32_t)cmin.x, (uint32_t)cmin.y, (uint32_t)(cmax.x - cmin.x),
                                 (uint32_t)(cmax.y - cmin.y) };
                dkCmdBufSetScissors(cmdbuf, 0, &sc, 1);

                uint32_t texId = (uint32_t)(uintptr_t)cmd->GetTexID();
                if (texId >= textures.size() || !textures[texId].hasImage) {
                    texId = imguiFontTex;
                }
                const DkResHandle h = dkMakeTextureHandle(texId, kImGuiSampler);
                if (h != lastHandle) {
                    dkCmdBufBindTexture(cmdbuf, DkStage_Fragment, 0, h);
                    lastHandle = h;
                }
                textures[texId].lastUseSerial = barrierEpoch;
                dkCmdBufDrawIndexed(cmdbuf, DkPrimitive_Triangles, cmd->ElemCount, 1, idxBase + cmd->IdxOffset,
                                    (int32_t)(vtxBase + cmd->VtxOffset), 0);
            }
            vtxBase += cl->VtxBuffer.Size;
            idxBase += cl->IdxBuffer.Size;
        }
        // Fast3D draws after this rebind everything
        MarkAllDirty();
    }
};

// ---------------------------------------------------------------------------------------------
// 6. Entry points
// ---------------------------------------------------------------------------------------------

GfxRenderingAPIDeko3d::GfxRenderingAPIDeko3d(std::shared_ptr<Ship::ConsoleVariable> consoleVariables,
                                             std::shared_ptr<Ship::ResourceManager> resources)
    : mImpl(std::make_unique<Impl>(*this, std::move(consoleVariables), std::move(resources))) {
}

GfxRenderingAPIDeko3d::~GfxRenderingAPIDeko3d() {
    Shutdown();
}

void GfxRenderingAPIDeko3d::Shutdown() {
    mImpl->Shutdown();
}

const char* GfxRenderingAPIDeko3d::GetName() {
    return "deko3d";
}

int GfxRenderingAPIDeko3d::GetMaxTextureSize() {
    return 16384;
}

GfxClipParameters GfxRenderingAPIDeko3d::GetClipParameters() {
    return { false, mImpl->fbs[mImpl->curFb].invertY };
}

void GfxRenderingAPIDeko3d::UnloadShader(ShaderProgram* oldPrg) {
}

void GfxRenderingAPIDeko3d::LoadShader(ShaderProgram* newPrg) {
    mImpl->curProg = reinterpret_cast<ShaderProgramDk*>(newPrg);
}

void GfxRenderingAPIDeko3d::ClearShaderCache() {
    // Recorded draws keep the previous code in the GPU heap.
    for (auto& [key, program] : mImpl->programs) {
        program.stale = true;
    }
}

ShaderProgram* GfxRenderingAPIDeko3d::CreateAndLoadNewShader(uint64_t shaderId0, uint64_t shaderId1) {
    auto* prg = mImpl->CreateProgram(shaderId0, shaderId1);
    mImpl->curProg = prg;
    mImpl->shadersDirty = true;
    return reinterpret_cast<ShaderProgram*>(prg);
}

ShaderProgram* GfxRenderingAPIDeko3d::LookupShader(uint64_t shaderId0, uint64_t shaderId1) {
    auto it = mImpl->programs.find(std::make_pair(shaderId0, shaderId1));
    return it == mImpl->programs.end() || it->second.stale ? nullptr : reinterpret_cast<ShaderProgram*>(&it->second);
}

void GfxRenderingAPIDeko3d::ShaderGetInfo(ShaderProgram* prg, uint8_t* numInputs, bool usedTextures[2]) {
    auto* p = reinterpret_cast<ShaderProgramDk*>(prg);
    *numInputs = p->numInputs;
    usedTextures[0] = p->usedTextures[0];
    usedTextures[1] = p->usedTextures[1];
}

uint32_t GfxRenderingAPIDeko3d::NewTexture() {
    return mImpl->AllocTexId();
}

void GfxRenderingAPIDeko3d::SelectTexture(int tile, uint32_t textureId) {
    mImpl->curTexIds[tile] = textureId;
    mImpl->curTile = tile;
}

void GfxRenderingAPIDeko3d::UploadTexture(const uint8_t* rgba32Buf, uint32_t width, uint32_t height) {
    mImpl->UploadTexture(rgba32Buf, width, height);
}

void GfxRenderingAPIDeko3d::UploadTextureMip(const uint8_t* rgba32Buf, uint32_t width, uint32_t height, uint32_t level,
                                             uint32_t totalLevels) {
    mImpl->UploadTexture(rgba32Buf, width, height, level, totalLevels);
}

void GfxRenderingAPIDeko3d::SetSamplerParameters(int sampler, bool linear_filter, uint32_t cms, uint32_t cmt) {
    mImpl->SetSamplerParameters(sampler, linear_filter, cms, cmt);
}

void GfxRenderingAPIDeko3d::SetDepthTestAndMask(bool depth_test, bool z_upd) {
    mImpl->depthTest = depth_test;
    mImpl->depthMask = z_upd;
}

void GfxRenderingAPIDeko3d::SetZmodeDecal(bool decal) {
    mImpl->decal = decal;
}

void GfxRenderingAPIDeko3d::SetStrictDecal(bool on) {
    mImpl->strictDecal = on;
}

void GfxRenderingAPIDeko3d::SetViewport(int x, int y, int width, int height) {
    auto& i = *mImpl;
    if (i.vpX != x || i.vpY != y || i.vpW != width || i.vpH != height) {
        i.vpX = x;
        i.vpY = y;
        i.vpW = width;
        i.vpH = height;
        i.viewportDirty = true;
    }
}

void GfxRenderingAPIDeko3d::SetScissor(int x, int y, int width, int height) {
    auto& i = *mImpl;
    if (i.scX != x || i.scY != y || i.scW != width || i.scH != height) {
        i.scX = x;
        i.scY = y;
        i.scW = width;
        i.scH = height;
        i.scissorDirty = true;
    }
}

void GfxRenderingAPIDeko3d::SetUseAlpha(bool useAlpha) {
    mImpl->useAlpha = useAlpha;
}

void GfxRenderingAPIDeko3d::DrawTriangles(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris) {
    mImpl->DrawTriangles(buf_vbo, buf_vbo_len, buf_vbo_num_tris);
}

GfxRenderingAPIDeko3d::PreparedVertices::PreparedVertices(std::shared_ptr<const std::vector<float>> vertices)
    : mVertices(std::move(vertices)) {
}

GfxRenderingAPIDeko3d::PreparedVertices GfxRenderingAPIDeko3d::PrepareVertices(std::span<const float> vertices) {
    auto copy = std::make_shared<std::vector<float>>(vertices.size());
    if (!vertices.empty()) {
        memcpy(copy->data(), vertices.data(), vertices.size_bytes());
    }
    return PreparedVertices(std::move(copy));
}

void GfxRenderingAPIDeko3d::DrawPreparedTriangles(const PreparedVertices& vertices, std::span<const float> prefix,
                                                  std::span<const float> suffix) {
    mImpl->DrawPreparedTriangles(vertices.mVertices, prefix, suffix);
}

void GfxRenderingAPIDeko3d::Init() {
    mImpl->Init();
}

void GfxRenderingAPIDeko3d::OnResize() {
}

void GfxRenderingAPIDeko3d::StartFrame() {
    mImpl->StartFrame();
}

void GfxRenderingAPIDeko3d::EndFrame() {
    mImpl->EndFrame();
}

void GfxRenderingAPIDeko3d::FinishRender() {
}

int GfxRenderingAPIDeko3d::CreateFramebuffer() {
    return mImpl->CreateFramebuffer();
}

void GfxRenderingAPIDeko3d::UpdateFramebufferParameters(int fb_id, uint32_t width, uint32_t height, uint32_t msaa_level,
                                                        bool opengl_invertY, bool render_target, bool has_depth_buffer,
                                                        bool can_extract_depth) {
    // MSAA is not implemented: framebuffers are single-sampled and "resolves" are copies
    mImpl->UpdateFramebufferParameters(fb_id, width, height, opengl_invertY, has_depth_buffer);
}

void GfxRenderingAPIDeko3d::StartDrawToFramebuffer(int fbId, float noiseScale) {
    mImpl->StartDrawToFramebuffer(fbId, noiseScale);
}

void GfxRenderingAPIDeko3d::CopyFramebuffer(int fbDstId, int fbSrcId, int srcX0, int srcY0, int srcX1, int srcY1,
                                            int dstX0, int dstY0, int dstX1, int dstY1) {
    mImpl->CopyFramebuffer(fbDstId, fbSrcId, srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1);
}

void GfxRenderingAPIDeko3d::ClearFramebuffer(bool color, bool depth) {
    mImpl->ClearFramebuffer(color, depth);
}

void GfxRenderingAPIDeko3d::ClearDepthRegion(int x, int y, int w, int h) {
    mImpl->ClearDepthRegion(x, y, w, h);
}

void GfxRenderingAPIDeko3d::ReadFramebufferToCPU(int fbId, uint32_t width, uint32_t height, uint16_t* rgba16Buf) {
    mImpl->ReadFramebufferToCPU(fbId, width, height, rgba16Buf);
}

void GfxRenderingAPIDeko3d::ResolveMSAAColorBuffer(int fbIdTarget, int fbIdSrc) {
    auto& src = mImpl->fbs[fbIdSrc];
    auto& dst = mImpl->fbs[fbIdTarget];
    mImpl->CopyFramebuffer(fbIdTarget, fbIdSrc, 0, 0, src.width, src.height, 0, 0, dst.width, dst.height);
}

std::unordered_map<std::pair<float, float>, uint16_t, hash_pair_ff>
GfxRenderingAPIDeko3d::GetPixelDepth(int fb_id, const std::set<std::pair<float, float>>& coordinates) {
    return mImpl->GetPixelDepth(fb_id, coordinates);
}

void* GfxRenderingAPIDeko3d::GetFramebufferTextureId(int fbId) {
    return (void*)(uintptr_t)mImpl->fbs[fbId].texId;
}

bool GfxRenderingAPIDeko3d::IsFramebufferTextureFlipped(uintptr_t textureId) const {
    const auto& framebuffers = mImpl->fbs;
    const auto found = std::find_if(framebuffers.begin(), framebuffers.end(),
                                    [textureId](const FramebufferDk& fb) { return fb.texId == textureId; });
    return found != framebuffers.end() && found->invertY;
}

void GfxRenderingAPIDeko3d::SelectTextureFb(int fbId) {
    SelectTexture(0, mImpl->fbs[fbId].texId);
}

void GfxRenderingAPIDeko3d::DeleteTexture(uint32_t texId) {
    auto& i = *mImpl;
    if (texId == 0 || texId >= i.textures.size() || !i.textures[texId].allocated || i.textures[texId].isFramebuffer) {
        return;
    }
    TextureDk& t = i.textures[texId];
    DeferredFree d;
    if (t.hasImage) {
        d.mem = t.mem;
    }
    d.texId = texId;
    i.DeferFree(d);
    t = TextureDk{};
}

void GfxRenderingAPIDeko3d::SetTextureFilter(FilteringMode mode) {
    gfx_texture_cache_clear();
    mImpl->filterMode = mode;
}

FilteringMode GfxRenderingAPIDeko3d::GetTextureFilter() {
    return mImpl->filterMode;
}

void GfxRenderingAPIDeko3d::SetSrgbMode() {
    if (!mSrgbMode) {
        mSrgbMode = true;
        ClearShaderCache();
    }
}

ImTextureID GfxRenderingAPIDeko3d::GetTextureById(int id) {
    return reinterpret_cast<ImTextureID>((uintptr_t)id);
}

void GfxRenderingAPIDeko3d::SetCurrentPrimDepth(float depth) {
    mCurrentPrimDepth = depth;
}

void GfxRenderingAPIDeko3d::ImGuiInit() {
    // Resources are created on the first ImGui draw: the window and GUI start before Init()
}

void GfxRenderingAPIDeko3d::ImGuiShutdown() {
}

void GfxRenderingAPIDeko3d::ImGuiNewFrame() {
    // ImGui::NewFrame needs a built font atlas; the texture itself is uploaded on the first draw
    ImGuiIO& io = ImGui::GetIO();
    if (!io.Fonts->IsBuilt()) {
        io.Fonts->Build();
    }
}

void GfxRenderingAPIDeko3d::ImGuiRenderDrawData(ImDrawData* drawData) {
    mImpl->ImGuiRender(drawData);
}

void GfxRenderingAPIDeko3d::SetVsync(bool enabled) {
    mImpl->vsync = enabled;
}

} // namespace Fast
#endif
