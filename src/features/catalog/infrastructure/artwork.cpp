#include "core/diagnostics/thread_observation.hpp"
#include "core/constants/resources.hpp"
#include "core/constants/app_info.hpp"
#include "core/constants/error_text.hpp"
#include "features/catalog/infrastructure/artwork.hpp"
#include "core/network/http.hpp"
#include <SDL.h>
#include <SDL_image.h>
#include <curl/curl.h>
#include <webp/decode.h>
#include <algorithm>
#include <chrono>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#ifdef __SWITCH__
extern "C" {
#include <switch/result.h>
#include <switch/runtime/devices/fs_dev.h>
}
#endif
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace fog {
const char* artworkCertificateBundle(const std::string& url) noexcept {
    // VK serves the same cross-signed HARICA chain as its OAuth endpoints.
    // Use their existing root subset for native SSL's chain verification.
    if (validArtworkUrl(url) && url.compare(0, 18, "https://vkplay.ru/") == 0)
        return constants::resources::VkPlayOAuthCertificateBundle;
    return constants::resources::CertificateBundle;
}

namespace {
constexpr std::size_t maxTextures = 32;
constexpr std::size_t maxPending = 32;
// Keep failures across catalog pages and all fallback candidates, not only queued downloads.
constexpr std::size_t maxFailures = 2048;
constexpr std::size_t maxReady = 4;
// Let the remaining candidates finish their bounded requests before retrying the
// first failure. Four 10-second requests (including redirects) can exceed 30s.
constexpr auto failureBackoff = std::chrono::minutes(5);
// Disk records use a stable two-word hash for filenames and retain the entire
// validated public URL. A hash collision therefore becomes a miss, never a wrong cover.
constexpr char diskMagic[] = "FPNXART1";
constexpr std::size_t diskHeaderBytes = 16;
constexpr std::size_t diskChunk = 64 * 1024;
std::string diskName(const std::string& url) {
    std::uint64_t first = 14695981039346656037ULL;
    std::uint64_t second = 7809847782465536322ULL;
    for (unsigned char c : url) {
        first = (first ^ c) * 1099511628211ULL;
        second = (second ^ c) * 14029467366897019727ULL;
    }
    char name[64];
    std::snprintf(name, sizeof(name), "artwork-v1-%016llx%016llx.cache",
        static_cast<unsigned long long>(first), static_cast<unsigned long long>(second));
    return name;
}
bool diskFileName(const std::string& name) {
    constexpr std::size_t prefix = 11;
    if (name.size() != prefix + 32 + 6 && name.size() != prefix + 32 + 10) return false;
    if (name.compare(0, prefix, "artwork-v1-") != 0 ||
        name.compare(prefix + 32, 6, ".cache") != 0) return false;
    if (name.size() > prefix + 32 + 6 && name.compare(prefix + 32 + 6, 4, ".tmp") != 0) return false;
    return std::all_of(name.begin() + prefix, name.begin() + prefix + 32, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
void putWord(std::uint8_t* bytes, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes[i] = static_cast<std::uint8_t>(value >> (8 * i));
}
std::uint32_t getWord(const std::uint8_t* bytes) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) value |= static_cast<std::uint32_t>(bytes[i]) << (8 * i);
    return value;
}
struct CloseDirectory { void operator()(DIR* value) const { (void)closedir(value); } };
struct CloseFile { void operator()(FILE* value) const { (void)fclose(value); } };
class ArtworkDisk {
    struct Entry { std::string path; std::size_t size; std::time_t modified; };
    ArtworkDiskOptions options_;
    const std::atomic_bool& cancelled_;
    bool enabled_ = false;
    bool createDirectory() {
        // Reject symlinks at every component; all removals below stay in this directory.
        for (std::size_t end = 0; end <= options_.directory.size(); ++end) {
            if (end != options_.directory.size() && options_.directory[end] != '/') continue;
            const auto part = options_.directory.substr(0, end);
            if (part.empty()) continue;
            if (cancelled_.load(std::memory_order_relaxed)) return false;
            struct stat info{};
            // libnx device roots use the slash form (sdmc:/). Never attempt
            // to create a device name as if it were a normal directory.
            if (part.back() == ':') {
                const auto deviceRoot = part + '/';
                if (lstat(deviceRoot.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return false;
                continue;
            }
            if (lstat(part.c_str(), &info) == 0) {
                if (!S_ISDIR(info.st_mode)) return false;
            } else if (errno != ENOENT || mkdir(part.c_str(), 0755) != 0) return false;
        }
        return true;
    }
    // Scan with bounded metadata, including crash leftovers. Only our exact
    // filename namespace is managed; unrelated files and symlinks are untouched.
    bool trim(std::size_t reserveBytes, std::size_t reserveFiles) {
        std::unique_ptr<DIR, CloseDirectory> directory(opendir(options_.directory.c_str()));
        if (!directory || reserveBytes > options_.maxBytes || reserveFiles > options_.maxFiles) return false;
        std::vector<Entry> kept;
        std::size_t total = 0;
        bool success = true;
        while (const auto* item = readdir(directory.get())) {
            if (cancelled_.load(std::memory_order_relaxed)) return false;
            const std::string name(item->d_name);
            if (!diskFileName(name)) continue;
            const auto path = options_.directory + '/' + name;
            struct stat info{};
            if (lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) continue;
            if (name.size() > 49 || info.st_size < 0 ||
                static_cast<std::uint64_t>(info.st_size) > maxArtworkBytes + diskHeaderBytes + 1024) {
                if (unlink(path.c_str()) != 0) success = false;
                continue;
            }
            kept.push_back({path, static_cast<std::size_t>(info.st_size), info.st_mtime});
            total += kept.back().size;
            while (!kept.empty() && (total > options_.maxBytes - reserveBytes ||
                    kept.size() > options_.maxFiles - reserveFiles)) {
                const auto oldest = std::min_element(kept.begin(), kept.end(), [](const auto& a, const auto& b) {
                    return a.modified < b.modified || (a.modified == b.modified && a.path < b.path);
                });
                if (unlink(oldest->path.c_str()) != 0) success = false;
                total -= oldest->size;
                kept.erase(oldest);
            }
        }
        return success;
    }
    bool readBytes(FILE* file, std::uint8_t* bytes, std::size_t size) {
        for (std::size_t offset = 0; offset < size;) {
            if (cancelled_.load(std::memory_order_relaxed)) return false;
            const auto amount = std::min(size - offset, diskChunk);
            const auto count = fread(bytes + offset, 1, amount, file);
            if (count != amount) return false;
            offset += count;
        }
        return true;
    }
    bool writeBytes(int descriptor, const void* data, std::size_t size) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        for (std::size_t offset = 0; offset < size;) {
            if (cancelled_.load(std::memory_order_relaxed)) return false;
            const auto count = ::write(descriptor, bytes + offset, std::min(size - offset, diskChunk));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return false;
            offset += static_cast<std::size_t>(count);
        }
        return true;
    }
public:
    ArtworkDisk(ArtworkDiskOptions options, const std::atomic_bool& cancelled)
        : options_(std::move(options)), cancelled_(cancelled) {
        options_.maxBytes = std::min(options_.maxBytes, std::size_t{128 * 1024 * 1024});
        options_.maxFiles = std::min(options_.maxFiles, std::size_t{256});
        while (!options_.directory.empty() && options_.directory.back() == '/') options_.directory.pop_back();
    }
    void initialize() noexcept {
        try {
            enabled_ = !options_.directory.empty() && options_.maxFiles && options_.maxBytes &&
                createDirectory() && trim(0, 0);
        } catch (...) { enabled_ = false; }
    }
    void discard(const std::string& url) noexcept {
        if (!enabled_) return;
        try {
            const auto path = options_.directory + '/' + diskName(url);
            struct stat info{};
            if (lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode)) (void)unlink(path.c_str());
        } catch (...) { /* The disk cache is always optional. */ }
    }
    std::vector<std::uint8_t> read(const std::string& url) noexcept {
        if (!enabled_) return {};
        try {
            const auto path = options_.directory + '/' + diskName(url);
            struct stat info{};
            if (lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) ||
                info.st_size < static_cast<off_t>(diskHeaderBytes) ||
                static_cast<std::uint64_t>(info.st_size) > maxArtworkBytes + diskHeaderBytes + 1024) return {};
            std::unique_ptr<FILE, CloseFile> file(fopen(path.c_str(), "rb"));
            std::array<std::uint8_t, diskHeaderBytes> header{};
            if (!file || !readBytes(file.get(), header.data(), header.size()) ||
                std::memcmp(header.data(), diskMagic, 8) != 0) return {};
            const auto urlSize = getWord(header.data() + 8);
            const auto payloadSize = getWord(header.data() + 12);
            if (urlSize != url.size() || !payloadSize || payloadSize > maxArtworkBytes ||
                static_cast<std::uint64_t>(info.st_size) != diskHeaderBytes + urlSize + payloadSize) return {};
            std::vector<std::uint8_t> storedUrl(urlSize);
            if (!readBytes(file.get(), storedUrl.data(), storedUrl.size()) ||
                !std::equal(storedUrl.begin(), storedUrl.end(), url.begin())) return {};
            std::vector<std::uint8_t> bytes(payloadSize);
            if (!readBytes(file.get(), bytes.data(), bytes.size())) return {};
            return bytes;
        } catch (...) { return {}; }
    }
    void touch(const std::string& url) noexcept {
        if (!enabled_) return;
        try { (void)utime((options_.directory + '/' + diskName(url)).c_str(), nullptr); }
        catch (...) { /* Recency updates are best effort. */ }
    }
    void write(const std::string& url, const std::vector<std::uint8_t>& bytes) noexcept {
        if (!enabled_ || cancelled_.load(std::memory_order_relaxed)) return;
        std::string temporary;
        try {
            const auto recordSize = diskHeaderBytes + url.size() + bytes.size();
            if (recordSize > options_.maxBytes || !trim(recordSize, 1)) return;
            const auto path = options_.directory + '/' + diskName(url);
            temporary = path + ".tmp";
            // Exclusive creation never follows an existing symlink or truncates a user file.
            const int descriptor = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (descriptor < 0) return;
            std::array<std::uint8_t, diskHeaderBytes> header{};
            std::memcpy(header.data(), diskMagic, 8);
            putWord(header.data() + 8, static_cast<std::uint32_t>(url.size()));
            putWord(header.data() + 12, static_cast<std::uint32_t>(bytes.size()));
            bool okay = writeBytes(descriptor, header.data(), header.size()) &&
                writeBytes(descriptor, url.data(), url.size()) &&
                writeBytes(descriptor, bytes.data(), bytes.size()) && fsync(descriptor) == 0;
            if (close(descriptor) != 0) okay = false;
            if (!okay || cancelled_.load(std::memory_order_relaxed)) { (void)unlink(temporary.c_str()); return; }
            // Horizon rename does not replace an existing target. A missing cache
            // record after interruption is harmless; readers never see partial data.
            struct stat info{};
            if (lstat(path.c_str(), &info) == 0 &&
                (!S_ISREG(info.st_mode) || unlink(path.c_str()) != 0)) {
                (void)unlink(temporary.c_str()); return;
            }
            if (std::rename(temporary.c_str(), path.c_str()) != 0) { (void)unlink(temporary.c_str()); return; }
#ifdef __SWITCH__
            FsFileSystem* device = nullptr;
            char translated[FS_MAX_PATH];
            if (fsdevTranslatePath(path.c_str(), &device, translated) >= 0 && device) (void)fsFsCommit(device);
#endif
        } catch (...) {
            if (!temporary.empty()) (void)unlink(temporary.c_str());
        }
    }
};
struct DownloadBuffer {
    std::vector<std::uint8_t> bytes;
    const std::atomic_bool* cancelled = nullptr;
};
std::size_t writeImage(char* data, std::size_t size, std::size_t count, void* userdata) noexcept {
    auto& buffer = *static_cast<DownloadBuffer*>(userdata);
    if (buffer.cancelled->load(std::memory_order_relaxed) ||
        (size != 0 && count > (std::numeric_limits<std::size_t>::max)() / size)) return 0;
    const auto bytes = size * count;
    if (bytes > maxArtworkBytes - buffer.bytes.size()) return 0;
    try { buffer.bytes.insert(buffer.bytes.end(), data, data + bytes); }
    catch (...) { return 0; }
    return bytes;
}
int imageProgress(void* data, curl_off_t total, curl_off_t, curl_off_t, curl_off_t) noexcept {
    return static_cast<const std::atomic_bool*>(data)->load(std::memory_order_relaxed) ||
        total > static_cast<curl_off_t>(maxArtworkBytes) ? 1 : 0;
}
// Reasons are local bounded categories. Exception text and SDL/curl error strings
// never enter diagnostics.
struct DownloadObservation { unsigned curl = 0; long http = 0; };
struct DecodeFailure : std::runtime_error {
    unsigned reason;
    DecodeFailure(const char* message, unsigned value) : std::runtime_error(message), reason(value) {}
};
std::size_t artworkSource(const std::string& url) {
    if (url.compare(0, 18, "https://vkplay.ru/") == 0) return 3;
    if (url.compare(0, 23, "https://fogplay.mts.ru/") == 0) return 1;
    if (url.compare(0, 15, "https://shared.") == 0) return 2;
    return 0;
}
void checkCurl(CURLcode result, DownloadObservation& observation) {
    observation.curl = static_cast<unsigned>(result);
    if (result != CURLE_OK) throw std::runtime_error(fog::constants::error::Catalog::ArtworkHTTPSRequestFailed);
}
std::vector<std::uint8_t> downloadArtwork(const std::string& requested,
                                        const std::atomic_bool& cancelled, DownloadObservation& observation) {
    // One budget for the complete chain: redirect hops must not multiply the
    // timeout and keep visible cards from reaching the next artwork candidate.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    std::string url = requested;
    for (unsigned redirect = 0; redirect <= 3; ++redirect) {
        if (cancelled.load(std::memory_order_relaxed)) throw std::runtime_error(fog::constants::error::Catalog::ArtworkCancelled);
        const auto remaining = static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count());
        if (remaining <= 0) throw std::runtime_error(fog::constants::error::Catalog::ArtworkRequestDeadlineReached);
        if (!validArtworkUrl(url)) throw std::runtime_error(fog::constants::error::Catalog::ArtworkURLRejected);
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), &curl_easy_cleanup);
        if (!handle) throw std::runtime_error(fog::constants::error::Catalog::CannotInitializeArtworkHTTPSRequest);
        DownloadBuffer buffer{{}, &cancelled};
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_URL, url.c_str()), observation);
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_USERAGENT, fog::constants::common::UserAgent), observation);
#if LIBCURL_VERSION_NUM >= 0x075500
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_PROTOCOLS_STR, "https"), observation);
#else
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_PROTOCOLS, CURLPROTO_HTTPS), observation);
#endif
#ifdef __SWITCH__
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_CAINFO, artworkCertificateBundle(url)), observation);
#endif
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_SSL_VERIFYPEER, 1L), observation);
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_SSL_VERIFYHOST, 2L), observation);
        // Never let curl follow an unvalidated Location (even for HTTPS).
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_FOLLOWLOCATION, 0L), observation);
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_CONNECTTIMEOUT_MS, std::min(4000L, remaining)), observation);
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_TIMEOUT_MS, remaining), observation);
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_NOSIGNAL, 1L), observation);
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(maxArtworkBytes)), observation);
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_NOPROGRESS, 0L), observation);
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_XFERINFOFUNCTION, &imageProgress), observation);
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_XFERINFODATA, &cancelled), observation);
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_WRITEFUNCTION, &writeImage), observation);
        checkCurl(curl_easy_setopt(handle.get(), CURLOPT_WRITEDATA, &buffer), observation);
        checkCurl(curl_easy_perform(handle.get()), observation);
        long status = 0;
        checkCurl(curl_easy_getinfo(handle.get(), CURLINFO_RESPONSE_CODE, &status), observation);
        observation.http = status;
        if (status >= 300 && status < 400) {
            char* location = nullptr;
            checkCurl(curl_easy_getinfo(handle.get(), CURLINFO_REDIRECT_URL, &location), observation);
            if (!location || redirect == 3) throw std::runtime_error(fog::constants::error::Catalog::ArtworkRedirectRejected);
            url = location;
            continue;
        }
        if (status != 200) throw std::runtime_error(fog::constants::error::Catalog::ArtworkUnavailable);
        return std::move(buffer.bytes);
    }
    throw std::runtime_error(fog::constants::error::Catalog::ArtworkRedirectLimitReached);
}
}


namespace {
void validateDimensions(int width, int height) {
    if (width < 1 || height < 1 || width > 2048 || height > 2048 ||
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) > maxArtworkPixels)
        throw DecodeFailure(fog::constants::error::Catalog::InvalidArtworkDimensions, 2);
}
std::uint32_t bigEndian32(const std::uint8_t* data) {
    return (std::uint32_t(data[0]) << 24) | (std::uint32_t(data[1]) << 16) |
        (std::uint32_t(data[2]) << 8) | data[3];
}
std::pair<int, int> jpegDimensions(const std::vector<std::uint8_t>& bytes) {
    std::size_t offset = 2;
    while (offset + 1 < bytes.size()) {
        if (bytes[offset++] != 0xff) break;
        while (offset < bytes.size() && bytes[offset] == 0xff) ++offset;
        if (offset >= bytes.size()) break;
        const auto marker = bytes[offset++];
        if (marker == 0xda || marker == 0xd9 || marker == 0x00) break;
        if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) continue;
        if (offset + 2 > bytes.size()) break;
        const auto length = (std::size_t(bytes[offset]) << 8) | bytes[offset + 1];
        if (length < 2 || length > bytes.size() - offset) break;
        if (marker == 0xc0 || marker == 0xc1 || marker == 0xc2) {
            if (length < 8) break;
            const int height = (int(bytes[offset + 3]) << 8) | bytes[offset + 4];
            const int width = (int(bytes[offset + 5]) << 8) | bytes[offset + 6];
            validateDimensions(width, height);
            return {width, height};
        }
        offset += length;
    }
    throw DecodeFailure(fog::constants::error::Catalog::InvalidJPEGArtworkHeader, 4);
}
}
ArtworkPixels decodeArtwork(const std::vector<std::uint8_t>& bytes) {
    if (bytes.empty() || bytes.size() > maxArtworkBytes) throw DecodeFailure(fog::constants::error::Catalog::InvalidArtworkSize, 1);
    const bool webp = bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0 &&
        std::memcmp(bytes.data() + 8, "WEBP", 4) == 0;
    if (webp) {
        WebPBitstreamFeatures info{};
        if (WebPGetFeatures(bytes.data(), bytes.size(), &info) != VP8_STATUS_OK || info.has_animation)
            throw DecodeFailure(fog::constants::error::Catalog::InvalidWebPArtwork, 3);
        validateDimensions(info.width, info.height);
        ArtworkPixels pixels{info.width, info.height, {}};
        pixels.rgba.resize(static_cast<std::size_t>(info.width) * static_cast<std::size_t>(info.height) * 4);
        if (!WebPDecodeRGBAInto(bytes.data(), bytes.size(), pixels.rgba.data(), pixels.rgba.size(), info.width * 4))
            throw DecodeFailure(fog::constants::error::Catalog::ArtworkDecodeFailed, 8);
        return pixels;
    }
    constexpr std::uint8_t pngSignature[] = {137,80,78,71,13,10,26,10};
    int width = 0, height = 0;
    const char* format = nullptr;
    if (bytes.size() >= 33 && std::memcmp(bytes.data(), pngSignature, sizeof(pngSignature)) == 0 &&
        bigEndian32(bytes.data() + 8) == 13 && std::memcmp(bytes.data() + 12, "IHDR", 4) == 0) {
        const auto w = bigEndian32(bytes.data() + 16), h = bigEndian32(bytes.data() + 20);
        if (w > 2048 || h > 2048) throw DecodeFailure(fog::constants::error::Catalog::InvalidPNGArtworkDimensions, 5);
        width = static_cast<int>(w); height = static_cast<int>(h); format = "PNG";
        validateDimensions(width, height);
    } else if (bytes.size() >= 4 && bytes[0] == 0xff && bytes[1] == 0xd8) {
        const auto dimensions = jpegDimensions(bytes);
        width = dimensions.first; height = dimensions.second; format = "JPG";
    } else throw DecodeFailure(fog::constants::error::Catalog::UnsupportedArtworkFormat, 6);
    // Explicit loaders prevent SDL_image from attempting unrelated formats such as SVG.
    auto* input = SDL_RWFromConstMem(bytes.data(), static_cast<int>(bytes.size()));
    if (!input) throw DecodeFailure(fog::constants::error::Catalog::ArtworkMemoryStreamFailed, 7);
    std::unique_ptr<SDL_Surface, decltype(&SDL_FreeSurface)> decoded(
        format[0] == 'P' ? IMG_LoadPNG_RW(input) : IMG_LoadJPG_RW(input), &SDL_FreeSurface);
    SDL_RWclose(input);
    if (!decoded || decoded->w != width || decoded->h != height)
        throw DecodeFailure(fog::constants::error::Catalog::ArtworkDecodeFailed, 8);
    std::unique_ptr<SDL_Surface, decltype(&SDL_FreeSurface)> rgba(
        SDL_ConvertSurfaceFormat(decoded.get(), SDL_PIXELFORMAT_RGBA32, 0), &SDL_FreeSurface);
    if (!rgba) throw DecodeFailure(fog::constants::error::Catalog::ArtworkPixelConversionFailed, 9);
    ArtworkPixels pixels{width, height, {}};
    pixels.rgba.resize(static_cast<std::size_t>(width) * height * 4);
    for (int row = 0; row < height; ++row)
        std::memcpy(pixels.rgba.data() + static_cast<std::size_t>(row) * width * 4,
            static_cast<const std::uint8_t*>(rgba->pixels) + static_cast<std::size_t>(row) * rgba->pitch,
            static_cast<std::size_t>(width) * 4);
    return pixels;
}

struct ArtworkCache::Impl {
    // Initializing this guard on the UI thread creates the shared static curl runtime
    // before any download starts; it has process lifetime and cannot race worker teardown.
    HttpClient runtimeGuard;
    Downloader download;
    std::atomic_bool cancelled{false}, workCancelled{false};
    bool paused = false;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::string> queue;
    std::unordered_set<std::string> pending;
    struct Ready { std::string url; ArtworkPixels pixels; };
    std::deque<Ready> ready;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> failed;
    struct Texture { SDL_Texture* value; std::uint64_t used; bool hitReported = false; };
    std::unordered_map<std::string, Texture> textures;
    struct Counters {
        std::uint64_t empty = 0, rejected = 0, queued = 0, downloads = 0, diskHits = 0;
        std::uint64_t cacheHits = 0, loaded = 0, downloadErrors = 0, decodeErrors = 0, uploadErrors = 0;
        std::uint64_t capacityBlocked = 0, bytes = 0;
        unsigned curl = 0, errorCurl = 0, decodeReason = 0, uploadReason = 0;
        long http = 0, errorHttp = 0;
        int width = 0, height = 0;
    };
    std::array<Counters, 4> counters{};
    std::uint64_t revision = 1, reportedRevision = 0;
    std::chrono::steady_clock::time_point reportedAt = std::chrono::steady_clock::now();
    int imageLoaders = 0;
    std::uint64_t clock = 0;
    std::thread worker;
    ArtworkDisk disk;
    explicit Impl(Downloader supplied, ArtworkDiskOptions options)
        : download(std::move(supplied)), disk(std::move(options), cancelled) {
        // SDL_image's optional loaders initialize once on the UI thread, before the
        // worker can decode and concurrently with no UI asset initialization.
        // Retain the process-wide reference: UI branding uses these loaders too.
        static const int initializedLoaders = IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG);
        imageLoaders = initializedLoaders;
        worker = std::thread([this] { run(); });
    }
    void failedRequest(const std::string& url) noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        pending.erase(url); ++revision;
        try {
            if (failed.size() >= maxFailures) {
                const auto oldest = std::min_element(failed.begin(), failed.end(),
                    [](const auto& a, const auto& b) { return a.second < b.second; });
                failed.erase(oldest);
            }
            failed[url] = std::chrono::steady_clock::now();
        } catch (...) { /* Preserve the placeholder if memory is exhausted. */ }
    }
    void run() noexcept {
        fog::diagnostics::observeThread("artwork");
        disk.initialize();
        while (!cancelled.load(std::memory_order_relaxed)) {
            std::string url;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [this] { return cancelled.load(std::memory_order_relaxed) ||
                    (!paused && !queue.empty() && ready.size() < maxReady); });
                if (cancelled.load(std::memory_order_relaxed)) return;
                workCancelled = false;
                url = std::move(queue.front());
                queue.pop_front();
            }
            unsigned stage = 1;
            unsigned decodeReason = 10;
            DownloadObservation observation;
            try {
                auto bytes = disk.read(url);
                ArtworkPixels pixels;
                bool hit = false;
                if (!bytes.empty()) {
                    try { pixels = decodeArtwork(bytes); hit = true; }
                    catch (const DecodeFailure& error) {
                        { std::lock_guard<std::mutex> lock(mutex);
                          auto& stats = counters[artworkSource(url)];
                          ++stats.decodeErrors; stats.decodeReason = error.reason; ++revision; }
                        disk.discard(url);
                    }
                    catch (...) { disk.discard(url); }
                }
                if (cancelled.load(std::memory_order_relaxed)) return;
                if (workCancelled.load()) throw std::runtime_error("artwork paused");
                if (hit) {
                    disk.touch(url);
                    std::lock_guard<std::mutex> lock(mutex);
                    ++counters[artworkSource(url)].diskHits; ++revision;
                }
                else {
                    bytes = download ? download(url, workCancelled) : downloadArtwork(url, workCancelled, observation);
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        auto& stats = counters[artworkSource(url)];
                        ++stats.downloads; stats.bytes = bytes.size();
                        stats.curl = observation.curl; stats.http = observation.http; ++revision;
                    }
                    if (cancelled.load(std::memory_order_relaxed)) return;
                    if (workCancelled.load()) throw std::runtime_error("artwork paused");
                    stage = 2;
                    try { pixels = decodeArtwork(bytes); }
                    catch (const DecodeFailure& error) { decodeReason = error.reason; throw; }
                    if (workCancelled.load()) throw std::runtime_error("artwork paused");
                    disk.write(url, bytes);
                }
                std::lock_guard<std::mutex> lock(mutex);
                if (!cancelled.load(std::memory_order_relaxed)) {
                    ready.push_back({url, std::move(pixels)}); ++revision;
                }
            } catch (...) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (cancelled.load()) return;
                    if (workCancelled.load()) { queue.push_front(std::move(url)); ++revision; continue; }
                    auto& stats = counters[artworkSource(url)];
                    if (stage == 2) { ++stats.decodeErrors; stats.decodeReason = decodeReason; }
                    else {
                        ++stats.downloadErrors;
                        stats.curl = stats.errorCurl = observation.curl;
                        stats.http = stats.errorHttp = observation.http;
                    }
                    ++revision;
                }
                failedRequest(url);
            }
        }
    }
};
ArtworkCache::ArtworkCache(Downloader downloader, ArtworkDiskOptions disk)
    : impl_(std::make_unique<Impl>(std::move(downloader), std::move(disk))) {}
ArtworkCache::~ArtworkCache() { stop(); }
bool ArtworkCache::request(const std::string& url) {
    if (impl_->cancelled.load(std::memory_order_relaxed)) return false;
    if (!validArtworkUrl(url)) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto& stats = impl_->counters[artworkSource(url)];
        if (url.empty()) ++stats.empty; else ++stats.rejected;
        ++impl_->revision;
        return false;
    }
    if (auto found = impl_->textures.find(url); found != impl_->textures.end()) {
        found->second.used = ++impl_->clock;
        return true;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (const auto failed = impl_->failed.find(url); failed != impl_->failed.end()) {
        if (std::chrono::steady_clock::now() - failed->second < failureBackoff) return false;
        impl_->failed.erase(failed);
    }
    if (impl_->pending.count(url)) return true;
    if (impl_->pending.size() >= maxPending) {
        ++impl_->counters[artworkSource(url)].capacityBlocked; ++impl_->revision;
        return false;
    }
    impl_->pending.insert(url);
    try { impl_->queue.push_back(url); }
    catch (...) { impl_->pending.erase(url); throw; }
    ++impl_->counters[artworkSource(url)].queued; ++impl_->revision;
    impl_->wake.notify_one();
    return true;
}
bool ArtworkCache::request(const std::vector<std::string>& urls) {
    if (get(urls)) return true;
    const auto count = std::min(urls.size(), maxArtworkCandidates);
    for (std::size_t i = 0; i < count; ++i)
        if (request(urls[i])) return true;
    return false;
}
bool ArtworkCache::exhausted(const std::vector<std::string>& urls) const {
    const auto count = std::min(urls.size(), maxArtworkCandidates);
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& url = urls[i];
        if (!validArtworkUrl(url)) continue;
        if (impl_->textures.count(url) || impl_->pending.count(url)) return false;
        const auto failure = impl_->failed.find(url);
        if (failure == impl_->failed.end() || now - failure->second >= failureBackoff) return false;
    }
    return true;
}
SDL_Texture* ArtworkCache::get(const std::vector<std::string>& urls) {
    const auto count = std::min(urls.size(), maxArtworkCandidates);
    for (std::size_t i = 0; i < count; ++i)
        if (auto* texture = get(urls[i])) return texture;
    return nullptr;
}
void ArtworkCache::update(SDL_Renderer* renderer) {
    if (!renderer || impl_->cancelled.load(std::memory_order_relaxed)) return;
    // At most one upload per frame keeps the UI responsive.
    Impl::Ready item;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->paused || impl_->ready.empty()) return;
        item = std::move(impl_->ready.front());
        impl_->ready.pop_front();
        impl_->pending.erase(item.url); ++impl_->revision;
    }
    impl_->wake.notify_one();
    auto* surface = SDL_CreateRGBSurfaceWithFormatFrom(item.pixels.rgba.data(), item.pixels.width,
        item.pixels.height, 32, item.pixels.width * 4, SDL_PIXELFORMAT_RGBA32);
    if (!surface) {
        { std::lock_guard<std::mutex> lock(impl_->mutex);
          auto& stats = impl_->counters[artworkSource(item.url)];
          ++stats.uploadErrors; stats.uploadReason = 1; ++impl_->revision; }
        impl_->failedRequest(item.url); return;
    }
    auto* texture = SDL_CreateTextureFromSurface(renderer, surface);
    SDL_FreeSurface(surface);
    if (!texture) {
        { std::lock_guard<std::mutex> lock(impl_->mutex);
          auto& stats = impl_->counters[artworkSource(item.url)];
          ++stats.uploadErrors; stats.uploadReason = 2; ++impl_->revision; }
        impl_->failedRequest(item.url); return;
    }
    if (impl_->textures.size() >= maxTextures) {
        const auto oldest = std::min_element(impl_->textures.begin(), impl_->textures.end(),
            [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
        SDL_DestroyTexture(oldest->second.value);
        impl_->textures.erase(oldest);
    }
    try { impl_->textures.emplace(item.url, Impl::Texture{texture, ++impl_->clock}); }
    catch (...) { SDL_DestroyTexture(texture); throw; }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto& stats = impl_->counters[artworkSource(item.url)];
    ++stats.loaded; stats.width = item.pixels.width; stats.height = item.pixels.height; ++impl_->revision;
}
SDL_Texture* ArtworkCache::get(const std::string& url) {
    const auto found = impl_->textures.find(url);
    if (found == impl_->textures.end()) return nullptr;
    found->second.used = ++impl_->clock;
    if (!found->second.hitReported) {
        found->second.hitReported = true;
        std::lock_guard<std::mutex> lock(impl_->mutex);
        ++impl_->counters[artworkSource(url)].cacheHits; ++impl_->revision;
    }
    return found->second.value;
}
bool ArtworkCache::pollDiagnostic(std::string& event, bool force) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->reportedRevision == impl_->revision ||
        (!force && now - impl_->reportedAt < std::chrono::seconds(5))) return false;
    std::ostringstream text;
    text << "Artwork loaders=" << impl_->imageLoaders << " paused=" << impl_->paused
         << " queued=" << impl_->queue.size() << " pending=" << impl_->pending.size()
         << " ready=" << impl_->ready.size() << " failed=" << impl_->failed.size();
    // source 0 unknown (including empty), 1 MTS, 2 Steam, 3 VK.
    for (std::size_t source = 0; source < impl_->counters.size(); ++source) {
        const auto& stats = impl_->counters[source];
        text << " [source=" << source << " empty=" << stats.empty << " rejected=" << stats.rejected
             << " enqueued=" << stats.queued << " downloaded=" << stats.downloads
             << " diskHit=" << stats.diskHits << " cacheHit=" << stats.cacheHits << " loaded=" << stats.loaded
             << " downloadError=" << stats.downloadErrors << " curl=" << stats.curl << " http=" << stats.http
             << " errorCurl=" << stats.errorCurl << " errorHttp=" << stats.errorHttp
             << " decodeError=" << stats.decodeErrors << " decodeReason=" << stats.decodeReason
             << " uploadError=" << stats.uploadErrors << " uploadReason=" << stats.uploadReason
             << " capacity=" << stats.capacityBlocked << " bytes=" << stats.bytes
             << " width=" << stats.width << " height=" << stats.height << ']';
    }
    event = text.str();
    impl_->reportedRevision = impl_->revision; impl_->reportedAt = now;
    return true;
}
void ArtworkCache::setPaused(bool paused) noexcept {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->paused != paused) ++impl_->revision;
        impl_->paused = paused;
        if (paused) impl_->workCancelled = true;
    }
    impl_->wake.notify_all();
}
void ArtworkCache::stop() noexcept {
    // Match the condition-variable predicate's mutex so cancellation cannot be
    // notified between its last predicate check and entering the wait.
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->cancelled.store(true, std::memory_order_relaxed);
        impl_->workCancelled = true;
    }
    impl_->wake.notify_all();
    if (impl_->worker.joinable()) impl_->worker.join();
    for (const auto& item : impl_->textures) SDL_DestroyTexture(item.second.value);
    impl_->textures.clear();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->queue.clear();
    impl_->ready.clear();
    impl_->pending.clear();
    impl_->failed.clear();
}
}

