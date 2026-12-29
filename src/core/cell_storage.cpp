#include <aowis/hydrology/cell_storage.h>

#include <atomic>
#include <stdexcept>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace Aowis::Hydrology
{
namespace
{
[[noreturn]] void failed(std::size_t bytes, bool full)
{
    throw std::runtime_error(full
        ? "Not enough disk space for the calculation: another " +
            std::to_string(bytes / 1000000 + 1) + " MB are needed"
        : std::string("Cannot create a temporary file for the calculation"));
}
} // namespace

// What Windows needs to end a mapping; elsewhere its address is enough.
struct CellStorage::Mapping
{
#if defined(_WIN32)
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE section = nullptr;
#endif
};

CellStorage::CellStorage(std::filesystem::path folder, std::uint64_t memory_bytes)
    : folder(std::move(folder)), memory_bytes(memory_bytes)
{
}

CellStorage::~CellStorage() = default;

std::uint64_t CellStorage::peakBytes() const
{
    const std::lock_guard<std::mutex> lock(this->mutex);
    return this->peak_bytes;
}

#if defined(_WIN32)
void *CellStorage::allocate(std::size_t bytes)
{
    static std::atomic<std::uint64_t> next_number = 0;
    const std::filesystem::path path = this->folder /
        (".cells-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++next_number) + ".tmp");
    Mapping mapping;
    mapping.file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (mapping.file == INVALID_HANDLE_VALUE) failed(bytes, false);
    LARGE_INTEGER size;
    size.QuadPart = LONGLONG(bytes);
    // Extending a file reserves its space.
    if (!SetFilePointerEx(mapping.file, size, nullptr, FILE_BEGIN) || !SetEndOfFile(mapping.file))
    {
        const bool full = GetLastError() == ERROR_DISK_FULL || GetLastError() == ERROR_HANDLE_DISK_FULL;
        CloseHandle(mapping.file);
        failed(bytes, full);
    }
    mapping.section = CreateFileMappingW(mapping.file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    void *address = mapping.section != nullptr
        ? MapViewOfFile(mapping.section, FILE_MAP_ALL_ACCESS, 0, 0, bytes) : nullptr;
    if (address == nullptr)
    {
        if (mapping.section != nullptr) CloseHandle(mapping.section);
        CloseHandle(mapping.file);
        failed(bytes, false);
    }
    const std::lock_guard<std::mutex> lock(this->mutex);
    this->mappings.emplace(address, mapping);
    this->used_bytes += bytes;
    this->peak_bytes = std::max(this->peak_bytes, this->used_bytes);
    return address;
}

void CellStorage::release(void *address, std::size_t bytes) noexcept
{
    const std::lock_guard<std::mutex> lock(this->mutex);
    const std::map<void *, Mapping>::iterator found = this->mappings.find(address);
    if (found == this->mappings.end()) return;
    UnmapViewOfFile(address);
    CloseHandle(found->second.section);
    CloseHandle(found->second.file);
    this->mappings.erase(found);
    this->used_bytes -= bytes;
}
#else
void *CellStorage::allocate(std::size_t bytes)
{
    std::string path = (this->folder / ".cells-XXXXXX").string();
    const int file = ::mkstemp(path.data());
    if (file < 0) failed(bytes, errno == ENOSPC);
    // Without a name the file disappears together with its mapping.
    ::unlink(path.c_str());
    // Reserve the space now. Running out of it later, while writing to memory
    // that is mapped, would end the process.
#if defined(__APPLE__)
    fstore_t space{};
    space.fst_flags = F_ALLOCATEALL;
    space.fst_posmode = F_PEOFPOSMODE;
    space.fst_length = off_t(bytes);
    int problem = ::fcntl(file, F_PREALLOCATE, &space) == -1 ? errno : 0;
    if (problem == ENOTSUP) problem = 0;
    if (problem == 0 && ::ftruncate(file, off_t(bytes)) != 0) problem = errno;
#else
    int problem = ::posix_fallocate(file, 0, off_t(bytes));
    if (problem == EOPNOTSUPP || problem == EINVAL)
        problem = ::ftruncate(file, off_t(bytes)) == 0 ? 0 : errno;
#endif
    if (problem != 0)
    {
        ::close(file);
        failed(bytes, problem == ENOSPC || problem == EDQUOT || problem == EFBIG);
    }
    void *address = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    ::close(file); // the mapping keeps it
    if (address == MAP_FAILED) failed(bytes, false);
    const std::lock_guard<std::mutex> lock(this->mutex);
    this->used_bytes += bytes;
    this->peak_bytes = std::max(this->peak_bytes, this->used_bytes);
    return address;
}

void CellStorage::release(void *address, std::size_t bytes) noexcept
{
    ::munmap(address, bytes);
    const std::lock_guard<std::mutex> lock(this->mutex);
    this->used_bytes -= bytes;
}
#endif

} // namespace Aowis::Hydrology
