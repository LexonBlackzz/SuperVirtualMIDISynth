// MappedMidiFile::OpenAny: compressed and archived MIDIs for the offline tools.
//
// Each layer is unpacked into a temporary file in the archive's folder (the
// system temp folder if that one is not writable), and the next layer is read
// from there, until the bytes are a MIDI.  The temporary files are deleted on
// close (Windows) or unlinked right after creation (POSIX), so nothing is left
// behind even when the process dies.  Formats are told apart by their magic
// bytes.  An archive with several files gives the largest one whose name looks
// like a MIDI (possibly compressed or archived again).
#include "events/MidiStream.h"

#include "lzma/7z.h"
#include "lzma/7zAlloc.h"
#include "lzma/7zCrc.h"
#include "lzma/Alloc.h"
#include "lzma/Sha256.h"
#include "lzma/Xz.h"
#include "lzma/XzCrc64.h"
#include "miniz/miniz.h"
#include "zstd/zstd.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <codecvt>
#include <cstdlib>
#include <fcntl.h>
#include <locale>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace svms {
namespace {

constexpr int kMaxLayers = 8;
constexpr size_t kChunk = size_t(4) << 20;

// A file read by position or in sequence: the input path or a temporary file.
class File {
public:
    File() = default;
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File() { Close(); }

#if defined(_WIN32)
    bool OpenRead(const std::wstring& path) {
        handle_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        return handle_ != INVALID_HANDLE_VALUE;
    }
    bool CreateTemp(const std::wstring& dir) {
        static volatile LONG counter = 0;
        for (int attempt = 0; attempt < 64; ++attempt) {
            const std::wstring name = dir + L"\\svms_unpack_" +
                std::to_wstring(GetCurrentProcessId()) + L"_" +
                std::to_wstring(InterlockedIncrement(&counter)) + L".tmp";
            handle_ = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                  CREATE_NEW,
                                  FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                                  nullptr);
            if (handle_ != INVALID_HANDLE_VALUE) return true;
            if (GetLastError() != ERROR_FILE_EXISTS) return false;
        }
        return false;
    }
    size_t Read(void* buffer, size_t size) {
        uint8_t* out = static_cast<uint8_t*>(buffer);
        size_t done = 0;
        while (done < size) {
            DWORD got = 0;
            const DWORD want = static_cast<DWORD>((std::min)(size - done, size_t(1) << 30));
            if (!ReadFile(handle_, out + done, want, &got, nullptr) || got == 0) break;
            done += got;
        }
        return done;
    }
    bool Write(const void* data, size_t size) {
        const uint8_t* in = static_cast<const uint8_t*>(data);
        while (size != 0) {
            DWORD put = 0;
            const DWORD want = static_cast<DWORD>((std::min)(size, size_t(1) << 30));
            if (!WriteFile(handle_, in, want, &put, nullptr) || put == 0) return false;
            in += put;
            size -= put;
        }
        return true;
    }
    bool Seek(uint64_t position) {
        LARGE_INTEGER at;
        at.QuadPart = static_cast<LONGLONG>(position);
        return SetFilePointerEx(handle_, at, nullptr, FILE_BEGIN) != 0;
    }
    uint64_t Size() const {
        LARGE_INTEGER size{};
        return GetFileSizeEx(handle_, &size) ? static_cast<uint64_t>(size.QuadPart) : 0u;
    }
    void* Release() { void* h = handle_; handle_ = INVALID_HANDLE_VALUE; return h; }
    void Close() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }
private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    bool OpenRead(const std::wstring& path) {
        std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
        fd_ = ::open(converter.to_bytes(path).c_str(), O_RDONLY);
        return fd_ >= 0;
    }
    bool CreateTemp(const std::wstring& dir) {
        std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
        std::string name = converter.to_bytes(dir) + "/svms_unpack_XXXXXX";
        fd_ = mkstemp(&name[0]);
        if (fd_ < 0) return false;
        ::unlink(name.c_str());
        return true;
    }
    size_t Read(void* buffer, size_t size) {
        uint8_t* out = static_cast<uint8_t*>(buffer);
        size_t done = 0;
        while (done < size) {
            const ssize_t got = ::read(fd_, out + done, size - done);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) break;
            done += static_cast<size_t>(got);
        }
        return done;
    }
    bool Write(const void* data, size_t size) {
        const uint8_t* in = static_cast<const uint8_t*>(data);
        while (size != 0) {
            const ssize_t put = ::write(fd_, in, size);
            if (put < 0 && errno == EINTR) continue;
            if (put <= 0) return false;
            in += put;
            size -= static_cast<size_t>(put);
        }
        return true;
    }
    bool Seek(uint64_t position) {
        return ::lseek(fd_, static_cast<off_t>(position), SEEK_SET) >= 0;
    }
    uint64_t Size() const {
        struct stat status{};
        return fstat(fd_, &status) == 0 ? static_cast<uint64_t>(status.st_size) : 0u;
    }
    int Release() { const int fd = fd_; fd_ = -1; return fd; }
    void Close() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
    }
private:
    int fd_ = -1;
#endif
};

enum class Kind { Midi, Xz, Zstd, Gzip, Zip, SevenZip, Tar, Unknown };

Kind Detect(const uint8_t* head, size_t size) {
    auto starts = [&](const char* magic, size_t length) {
        return size >= length && std::memcmp(head, magic, length) == 0;
    };
    if (starts("MThd", 4) || starts("RIFF", 4)) return Kind::Midi;
    if (starts("\xFD" "7zXZ\0", 6)) return Kind::Xz;
    if (starts("\x28\xB5\x2F\xFD", 4)) return Kind::Zstd;
    if (starts("\x1F\x8B", 2)) return Kind::Gzip;
    if (starts("PK\x03\x04", 4) || starts("PK\x05\x06", 4)) return Kind::Zip;
    if (starts("7z\xBC\xAF\x27\x1C", 6)) return Kind::SevenZip;
    if (size >= 262 && std::memcmp(head + 257, "ustar", 5) == 0) return Kind::Tar;
    return Kind::Unknown;
}

// Whether an archive entry may hold the MIDI: a MIDI name, possibly with a
// compression or archive suffix.
bool IsCandidate(std::string name) {
    for (char& c : name) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    auto ends = [&](const char* suffix) {
        const size_t n = std::strlen(suffix);
        return name.size() >= n && name.compare(name.size() - n, n, suffix) == 0;
    };
    for (bool stripped = true; stripped;) {
        stripped = false;
        for (const char* suffix : {".gz", ".xz", ".zst", ".zstd"}) {
            if (ends(suffix)) {
                name.resize(name.size() - std::strlen(suffix));
                stripped = true;
            }
        }
    }
    for (const char* suffix : {".mid", ".midi", ".smf", ".kar", ".rmi", ".zip",
                               ".7z", ".tar", ".tgz", ".txz"}) {
        if (ends(suffix)) return true;
    }
    return false;
}

// ---- .xz (LZMA SDK) --------------------------------------------------------

struct XzIn { ISeqInStream vt; File* file; };
struct XzOut { ISeqOutStream vt; File* file; bool failed; };

SRes XzRead(ISeqInStreamPtr p, void* buffer, size_t* size) {
    const XzIn* in = reinterpret_cast<const XzIn*>(p);
    *size = in->file->Read(buffer, *size);
    return SZ_OK;
}
size_t XzWrite(ISeqOutStreamPtr p, const void* data, size_t size) {
    XzOut* out = const_cast<XzOut*>(reinterpret_cast<const XzOut*>(p));
    if (!out->file->Write(data, size)) { out->failed = true; return 0; }
    return size;
}

bool UnpackXz(File& in, File& out, std::string& error) {
    CXzDecMtHandle decoder = XzDecMt_Create(&g_Alloc, &g_MidAlloc);
    if (decoder == nullptr) { error = "out of memory for the .xz decoder"; return false; }
    CXzDecMtProps props;
    XzDecMtProps_Init(&props);
    props.inBufSize_ST = kChunk;
    props.outStep_ST = kChunk;
    XzIn source{{XzRead}, &in};
    XzOut sink{{XzWrite}, &out, false};
    CXzStatInfo stat;
    int isMT = 0;
    const SRes result = XzDecMt_Decode(decoder, &props, nullptr, 1, &sink.vt,
                                       &source.vt, &stat, &isMT, nullptr);
    XzDecMt_Destroy(decoder);
    if (sink.failed) { error = "cannot write the unpacked .xz layer (disk full?)"; return false; }
    if (result != SZ_OK) { error = "broken .xz data (code " + std::to_string(result) + ")"; return false; }
    return true;
}

// ---- .zst (zstd) -----------------------------------------------------------

bool UnpackZstd(File& in, File& out, std::string& error) {
    std::unique_ptr<ZSTD_DCtx, size_t (*)(ZSTD_DCtx*)> context(ZSTD_createDCtx(), ZSTD_freeDCtx);
    if (!context) { error = "out of memory for the .zst decoder"; return false; }
    // Long-distance archives (zstd --long) need a window above the default limit.
    ZSTD_DCtx_setParameter(context.get(), ZSTD_d_windowLogMax, 31);
    std::vector<uint8_t> input(ZSTD_DStreamInSize()), output(ZSTD_DStreamOutSize());
    size_t last = 0;
    bool any = false;
    for (;;) {
        const size_t got = in.Read(input.data(), input.size());
        if (got == 0) break;
        any = true;
        ZSTD_inBuffer source{input.data(), got, 0};
        while (source.pos < source.size) {
            ZSTD_outBuffer sink{output.data(), output.size(), 0};
            last = ZSTD_decompressStream(context.get(), &sink, &source);
            if (ZSTD_isError(last)) { error = std::string("broken .zst data: ") + ZSTD_getErrorName(last); return false; }
            if (!out.Write(output.data(), sink.pos)) { error = "cannot write the unpacked .zst layer (disk full?)"; return false; }
        }
    }
    // Drain what the decoder still holds after the last input byte.
    for (ZSTD_inBuffer none{nullptr, 0, 0}; any && last != 0;) {
        ZSTD_outBuffer sink{output.data(), output.size(), 0};
        last = ZSTD_decompressStream(context.get(), &sink, &none);
        if (ZSTD_isError(last)) { error = std::string("broken .zst data: ") + ZSTD_getErrorName(last); return false; }
        if (!out.Write(output.data(), sink.pos)) { error = "cannot write the unpacked .zst layer (disk full?)"; return false; }
        if (sink.pos == 0) { error = "truncated .zst data"; return false; }
    }
    return true;
}

// ---- .gz (miniz inflate, one or more members) ------------------------------

bool UnpackGzip(File& in, File& out, std::string& error) {
    std::vector<uint8_t> input(kChunk), output(kChunk);
    size_t have = 0, pos = 0;
    bool eof = false;
    // Makes at least `need` unread bytes available, keeping the unread tail.
    auto fill = [&](size_t need) {
        if (have - pos >= need || eof) return have - pos >= need;
        std::memmove(input.data(), input.data() + pos, have - pos);
        have -= pos;
        pos = 0;
        while (have < input.size() && !eof) {
            const size_t got = in.Read(input.data() + have, input.size() - have);
            if (got == 0) eof = true;
            have += got;
        }
        return have - pos >= need;
    };
    auto byte = [&]() { return input[pos++]; };
    for (bool first = true;; first = false) {
        if (!fill(10)) {
            if (first) { error = "truncated .gz header"; return false; }
            return true;  // end of the member chain (trailing padding ignored)
        }
        if (input[pos] != 0x1F || input[pos + 1] != 0x8B) {
            if (first) { error = "not .gz data"; return false; }
            return true;
        }
        if (input[pos + 2] != 8) { error = "unsupported .gz compression method"; return false; }
        const uint8_t flags = input[pos + 3];
        pos += 10;
        if (flags & 4) {
            if (!fill(2)) { error = "truncated .gz header"; return false; }
            size_t extra = byte();
            extra |= size_t(byte()) << 8;
            while (extra != 0) {
                if (!fill(1)) { error = "truncated .gz header"; return false; }
                const size_t skip = (std::min)(extra, have - pos);
                pos += skip;
                extra -= skip;
            }
        }
        for (int field = 0; field < 2; ++field) {  // file name, comment
            if (!(flags & (field == 0 ? 8 : 16))) continue;
            for (;;) {
                if (!fill(1)) { error = "truncated .gz header"; return false; }
                if (byte() == 0) break;
            }
        }
        if (flags & 2) {
            if (!fill(2)) { error = "truncated .gz header"; return false; }
            pos += 2;
        }
        mz_stream stream{};
        if (mz_inflateInit2(&stream, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) {
            error = "out of memory for the .gz decoder";
            return false;
        }
        mz_ulong crc = mz_crc32(0, nullptr, 0);
        uint64_t length = 0;
        int status = MZ_OK;
        while (status != MZ_STREAM_END) {
            if (!fill(1)) { mz_inflateEnd(&stream); error = "truncated .gz data"; return false; }
            stream.next_in = input.data() + pos;
            stream.avail_in = static_cast<unsigned int>(have - pos);
            stream.next_out = output.data();
            stream.avail_out = static_cast<unsigned int>(output.size());
            status = mz_inflate(&stream, MZ_NO_FLUSH);
            if (status != MZ_OK && status != MZ_STREAM_END && status != MZ_BUF_ERROR) {
                mz_inflateEnd(&stream);
                error = "broken .gz data";
                return false;
            }
            const size_t consumed =
                static_cast<size_t>(stream.next_in - input.data()) - pos;
            pos += consumed;
            const size_t produced = output.size() - stream.avail_out;
            // No progress: the decoder needs more input than is buffered.
            if (consumed == 0 && produced == 0 && status != MZ_STREAM_END &&
                !fill(have - pos + 1)) {
                mz_inflateEnd(&stream);
                error = "truncated .gz data";
                return false;
            }
            crc = mz_crc32(crc, output.data(), produced);
            length += produced;
            if (!out.Write(output.data(), produced)) {
                mz_inflateEnd(&stream);
                error = "cannot write the unpacked .gz layer (disk full?)";
                return false;
            }
        }
        mz_inflateEnd(&stream);
        if (!fill(8)) { error = "truncated .gz trailer"; return false; }
        uint32_t storedCrc = 0, storedLength = 0;
        for (int i = 0; i < 4; ++i) storedCrc |= uint32_t(byte()) << (8 * i);
        for (int i = 0; i < 4; ++i) storedLength |= uint32_t(byte()) << (8 * i);
        if (storedCrc != static_cast<uint32_t>(crc) ||
            storedLength != static_cast<uint32_t>(length)) {
            error = "corrupt .gz data (checksum mismatch)";
            return false;
        }
    }
}

// ---- .zip (miniz) ----------------------------------------------------------

size_t ZipRead(void* opaque, mz_uint64 offset, void* buffer, size_t size) {
    File* file = static_cast<File*>(opaque);
    return file->Seek(offset) ? file->Read(buffer, size) : 0u;
}
size_t ZipWrite(void* opaque, mz_uint64, const void* data, size_t size) {
    return static_cast<File*>(opaque)->Write(data, size) ? size : 0u;
}

bool UnpackZip(File& in, File& out, std::string& error) {
    mz_zip_archive zip{};
    zip.m_pRead = ZipRead;
    zip.m_pIO_opaque = &in;
    if (!mz_zip_reader_init(&zip, in.Size(), 0)) { error = "broken .zip archive"; return false; }
    mz_uint best = 0;
    mz_uint64 bestSize = 0;
    bool found = false;
    const mz_uint count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat) || stat.m_is_directory) continue;
        if (!IsCandidate(stat.m_filename)) continue;
        if (!found || stat.m_uncomp_size > bestSize) {
            best = i;
            bestSize = stat.m_uncomp_size;
            found = true;
        }
    }
    if (!found) { mz_zip_reader_end(&zip); error = "no MIDI file in the .zip archive"; return false; }
    const bool ok = mz_zip_reader_extract_to_callback(&zip, best, ZipWrite, &out, 0) != 0;
    if (!ok) error = std::string("cannot unpack the .zip entry: ") +
                     mz_zip_get_error_string(mz_zip_get_last_error(&zip));
    mz_zip_reader_end(&zip);
    return ok;
}

// ---- .7z (LZMA SDK) --------------------------------------------------------

struct SevenIn { ISeekInStream vt; File* file; uint64_t position; };

SRes SevenRead(ISeekInStreamPtr p, void* buffer, size_t* size) {
    SevenIn* in = const_cast<SevenIn*>(reinterpret_cast<const SevenIn*>(p));
    *size = in->file->Read(buffer, *size);
    in->position += *size;
    return SZ_OK;
}
SRes SevenSeek(ISeekInStreamPtr p, Int64* position, ESzSeek origin) {
    SevenIn* in = const_cast<SevenIn*>(reinterpret_cast<const SevenIn*>(p));
    int64_t base = 0;
    if (origin == SZ_SEEK_CUR) base = static_cast<int64_t>(in->position);
    else if (origin == SZ_SEEK_END) base = static_cast<int64_t>(in->file->Size());
    const int64_t target = base + *position;
    if (target < 0 || !in->file->Seek(static_cast<uint64_t>(target))) return SZ_ERROR_READ;
    in->position = static_cast<uint64_t>(target);
    *position = target;
    return SZ_OK;
}

bool Unpack7z(File& in, File& out, std::string& error) {
    SevenIn source{{SevenRead, SevenSeek}, &in, 0};
    in.Seek(0);
    std::vector<Byte> lookBuffer(size_t(1) << 18);
    CLookToRead2 look;
    LookToRead2_CreateVTable(&look, False);
    look.buf = lookBuffer.data();
    look.bufSize = lookBuffer.size();
    look.realStream = &source.vt;
    LookToRead2_INIT(&look);
    CSzArEx db;
    SzArEx_Init(&db);
    if (SzArEx_Open(&db, &look.vt, &g_Alloc, &g_Alloc) != SZ_OK) {
        SzArEx_Free(&db, &g_Alloc);
        error = "broken or unsupported .7z archive";
        return false;
    }
    UInt32 best = 0;
    UInt64 bestSize = 0;
    bool found = false;
    std::vector<UInt16> wide;
    for (UInt32 i = 0; i < db.NumFiles; ++i) {
        if (SzArEx_IsDir(&db, i)) continue;
        wide.resize(SzArEx_GetFileNameUtf16(&db, i, nullptr));
        SzArEx_GetFileNameUtf16(&db, i, wide.data());
        std::string name;  // only the ASCII suffix matters for the choice
        for (UInt16 c : wide) if (c != 0) name.push_back(c < 128 ? static_cast<char>(c) : '_');
        if (!IsCandidate(name)) continue;
        const UInt64 size = SzArEx_GetFileSize(&db, i);
        if (!found || size > bestSize) { best = i; bestSize = size; found = true; }
    }
    if (!found) { SzArEx_Free(&db, &g_Alloc); error = "no MIDI file in the .7z archive"; return false; }
    // Note: the LZMA SDK unpacks a whole solid block in memory, so a .7z
    // entry larger than the free memory fails here; a streaming 7z reader
    // would lift that.
    UInt32 blockIndex = 0xFFFFFFFFu;
    Byte* block = nullptr;
    size_t blockSize = 0, offset = 0, processed = 0;
    const SRes result = SzArEx_Extract(&db, &look.vt, best, &blockIndex, &block,
                                       &blockSize, &offset, &processed,
                                       &g_Alloc, &g_Alloc);
    bool ok = result == SZ_OK;
    if (!ok) error = "cannot unpack the .7z entry (code " + std::to_string(result) + ")";
    else if (!out.Write(block + offset, processed)) {
        error = "cannot write the unpacked .7z entry (disk full?)";
        ok = false;
    }
    ISzAlloc_Free(&g_Alloc, block);
    SzArEx_Free(&db, &g_Alloc);
    return ok;
}

// ---- .tar ------------------------------------------------------------------

uint64_t TarNumber(const uint8_t* field, size_t size) {
    if (field[0] & 0x80) {  // base-256 (sizes of 8 GB and over)
        uint64_t value = field[0] & 0x7F;
        for (size_t i = 1; i < size; ++i) value = (value << 8) | field[i];
        return value;
    }
    uint64_t value = 0;
    for (size_t i = 0; i < size && field[i] >= '0' && field[i] <= '7'; ++i)
        value = value * 8 + (field[i] - '0');
    return value;
}

bool UnpackTar(File& in, File& out, std::string& error) {
    in.Seek(0);
    uint8_t header[512];
    uint64_t position = 0, bestOffset = 0, bestSize = 0;
    bool found = false;
    std::string longName, paxName;
    uint64_t paxSize = UINT64_MAX;
    while (in.Read(header, 512) == 512) {
        position += 512;
        bool empty = true;
        for (uint8_t b : header) if (b != 0) { empty = false; break; }
        if (empty) break;
        uint64_t size = TarNumber(header + 124, 12);
        const char type = static_cast<char>(header[156]);
        const uint64_t padded = (size + 511) / 512 * 512;
        if (type == 'L' || type == 'x') {
            std::string data(static_cast<size_t>(size), '\0');
            if (in.Read(&data[0], data.size()) != data.size()) break;
            if (type == 'L') {
                longName = data.c_str();
            } else {
                // pax records: "<length> key=value\n"
                for (size_t at = 0; at < data.size();) {
                    const size_t space = data.find(' ', at);
                    const size_t length = std::strtoull(data.c_str() + at, nullptr, 10);
                    if (space == std::string::npos || length == 0) break;
                    const std::string record = data.substr(space + 1, at + length - space - 2);
                    if (record.compare(0, 5, "path=") == 0) paxName = record.substr(5);
                    if (record.compare(0, 5, "size=") == 0) paxSize = std::strtoull(record.c_str() + 5, nullptr, 10);
                    at += length;
                }
            }
            position += padded;
            if (!in.Seek(position)) break;
            continue;
        }
        if (paxSize != UINT64_MAX) size = paxSize;
        std::string name;
        if (!paxName.empty()) name = paxName;
        else if (!longName.empty()) name = longName;
        else {
            const std::string prefix(reinterpret_cast<const char*>(header + 345),
                                     strnlen(reinterpret_cast<const char*>(header + 345), 155));
            const std::string base(reinterpret_cast<const char*>(header),
                                   strnlen(reinterpret_cast<const char*>(header), 100));
            name = prefix.empty() ? base : prefix + "/" + base;
        }
        longName.clear();
        paxName.clear();
        paxSize = UINT64_MAX;
        if ((type == '0' || type == '\0' || type == '7') && IsCandidate(name) &&
            (!found || size > bestSize)) {
            bestOffset = position;
            bestSize = size;
            found = true;
        }
        position += (size + 511) / 512 * 512;
        if (!in.Seek(position)) break;
    }
    if (!found) { error = "no MIDI file in the .tar archive"; return false; }
    if (!in.Seek(bestOffset)) { error = "cannot read the .tar archive"; return false; }
    std::vector<uint8_t> buffer(kChunk);
    for (uint64_t left = bestSize; left != 0;) {
        const size_t want = static_cast<size_t>((std::min<uint64_t>)(left, buffer.size()));
        if (in.Read(buffer.data(), want) != want) { error = "truncated .tar entry"; return false; }
        if (!out.Write(buffer.data(), want)) { error = "cannot write the unpacked .tar entry (disk full?)"; return false; }
        left -= want;
    }
    return true;
}

const char* KindName(Kind kind) {
    switch (kind) {
        case Kind::Xz: return ".xz";
        case Kind::Zstd: return ".zst";
        case Kind::Gzip: return ".gz";
        case Kind::Zip: return ".zip";
        case Kind::SevenZip: return ".7z";
        case Kind::Tar: return ".tar";
        default: return "?";
    }
}

std::wstring FolderOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"/\\");
    if (slash == std::wstring::npos) return L".";
    if (slash == 0) return path.substr(0, 1);
    return path.substr(0, slash);
}

std::wstring SystemTempFolder() {
#if defined(_WIN32)
    wchar_t buffer[MAX_PATH + 1] = {};
    const DWORD length = GetTempPathW(MAX_PATH + 1, buffer);
    std::wstring folder(buffer, length);
    while (!folder.empty() && (folder.back() == L'\\' || folder.back() == L'/')) folder.pop_back();
    return folder;
#else
    const char* tmp = std::getenv("TMPDIR");
    std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
    return converter.from_bytes(tmp != nullptr && *tmp != '\0' ? tmp : "/tmp");
#endif
}

} // namespace

bool MappedMidiFile::OpenAny(const wchar_t* path, std::string& error) {
    Close();
    std::unique_ptr<File> input(new File());
    if (!input->OpenRead(path)) { error = "cannot open MIDI file"; return false; }
    static const bool tables = [] {
        CrcGenerateTable();
        Crc64GenerateTable();
        Sha256Prepare();
        return true;
    }();
    (void)tables;
    const std::wstring folder = FolderOf(path);
    for (int layer = 0; layer < kMaxLayers; ++layer) {
        uint8_t head[512] = {};
        const size_t got = input->Read(head, sizeof(head));
        const Kind kind = Detect(head, got);
        if (kind == Kind::Midi || kind == Kind::Unknown) {
            if (layer == 0) {
                // Not compressed: the plain path (and its own errors).
                input.reset();
                return Open(path, error);
            }
            if (kind == Kind::Unknown) { error = "the archive does not hold a MIDI file"; return false; }
            if (!input->Seek(0)) { error = "cannot read the unpacked MIDI"; return false; }
            return Adopt(input->Release(), error);
        }
        if (!input->Seek(0)) { error = "cannot read the archive"; return false; }
        std::unique_ptr<File> output(new File());
        if (!output->CreateTemp(folder) && !output->CreateTemp(SystemTempFolder())) {
            error = "cannot create a temporary file to unpack into";
            return false;
        }
        std::string why;
        bool ok = false;
        switch (kind) {
            case Kind::Xz: ok = UnpackXz(*input, *output, why); break;
            case Kind::Zstd: ok = UnpackZstd(*input, *output, why); break;
            case Kind::Gzip: ok = UnpackGzip(*input, *output, why); break;
            case Kind::Zip: ok = UnpackZip(*input, *output, why); break;
            case Kind::SevenZip: ok = Unpack7z(*input, *output, why); break;
            case Kind::Tar: ok = UnpackTar(*input, *output, why); break;
            default: break;
        }
        if (!ok) { error = std::string("cannot unpack ") + KindName(kind) + ": " + why; return false; }
        if (!output->Seek(0)) { error = "cannot read the unpacked layer"; return false; }
        input = std::move(output);
    }
    error = "too many nested archive layers";
    return false;
}

} // namespace svms
