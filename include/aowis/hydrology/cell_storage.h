#ifndef AOWIS_HYDROLOGY_CELL_STORAGE_H
#define AOWIS_HYDROLOGY_CELL_STORAGE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace Aowis::Hydrology
{

// Large arrays in temporary files instead of memory, for terrain that does not
// fit into it. The files are mapped: the operating system keeps in memory what
// is being worked on, as far as there is room, and leaves the rest on the disk.
// So calculations run on more cells than memory could hold, as long as they
// work through the terrain piece by piece.
class CellStorage
{
public:
    // The files have no name or are deleted with the last use, also if the
    // process ends unexpectedly. memory_bytes is what calculations should plan
    // to have in use at one time.
    CellStorage(std::filesystem::path folder, std::uint64_t memory_bytes);
    ~CellStorage();
    CellStorage(const CellStorage &) = delete;
    CellStorage &operator=(const CellStorage &) = delete;

    std::uint64_t memoryBytes() const { return this->memory_bytes; }
    // The most disk space that was in use at one time.
    std::uint64_t peakBytes() const;

    // Zeroed. Throws std::runtime_error if the disk has not enough space.
    void *allocate(std::size_t bytes);
    void release(void *address, std::size_t bytes) noexcept;

    // Smaller arrays are not worth a file.
    static constexpr std::size_t SmallestFileBytes = std::size_t(1) << 20;

private:
    struct Mapping;
    std::filesystem::path folder;
    std::uint64_t memory_bytes = 0;
    mutable std::mutex mutex;
    std::map<void *, Mapping> mappings;
    std::uint64_t used_bytes = 0;
    std::uint64_t peak_bytes = 0;
};

using CellStoragePointer = std::shared_ptr<CellStorage>;

// Allocates from memory, or with a storage from its files.
template <typename T>
class CellAllocator
{
public:
    using value_type = T;
    using propagate_on_container_copy_assignment = std::true_type;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;
    using is_always_equal = std::false_type;

    CellAllocator() = default;
    CellAllocator(CellStoragePointer storage) : storage(std::move(storage)) {}
    template <typename Other>
    CellAllocator(const CellAllocator<Other> &other) : storage(other.cellStorage()) {}

    const CellStoragePointer &cellStorage() const { return this->storage; }

    T *allocate(std::size_t count)
    {
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) throw std::bad_array_new_length();
        const std::size_t bytes = count * sizeof(T);
        if (onDisk(bytes)) return static_cast<T *>(this->storage->allocate(bytes));
        void *address = ::operator new(bytes);
        if (this->storage) std::memset(address, 0, bytes); // like a file, see construct()
        return static_cast<T *>(address);
    }
    void deallocate(T *address, std::size_t count) noexcept
    {
        const std::size_t bytes = count * sizeof(T);
        if (onDisk(bytes)) this->storage->release(address, bytes);
        else ::operator delete(address);
    }

    // Files begin zeroed. Writing the zeros again would make the disk store them.
    template <typename Element, typename... Arguments>
    void construct(Element *address, Arguments &&...arguments)
    {
        if constexpr (sizeof...(Arguments) == 0 && std::is_arithmetic_v<Element>)
        {
            if (!this->storage) ::new (static_cast<void *>(address)) Element();
        }
        else ::new (static_cast<void *>(address)) Element(std::forward<Arguments>(arguments)...);
    }

    template <typename Other>
    bool operator==(const CellAllocator<Other> &other) const
    {
        return this->storage == other.cellStorage();
    }

private:
    bool onDisk(std::size_t bytes) const
    {
        return this->storage && bytes >= CellStorage::SmallestFileBytes;
    }

    CellStoragePointer storage;
};

// A std::vector that can keep its elements in a CellStorage.
template <typename T>
class CellVector : public std::vector<T, CellAllocator<T>>
{
public:
    using Base = std::vector<T, CellAllocator<T>>;
    using Base::Base;
    CellVector() = default;
    CellVector(const CellStoragePointer &storage) : Base(CellAllocator<T>(storage)) {}
    CellVector(const std::vector<T> &values) : Base(values.begin(), values.end()) {}

    operator std::vector<T>() const { return std::vector<T>(this->begin(), this->end()); }

    CellStoragePointer storage() const { return this->get_allocator().cellStorage(); }
};

template <typename T>
bool operator==(const CellVector<T> &left, const std::vector<T> &right)
{
    return std::equal(left.begin(), left.end(), right.begin(), right.end());
}

} // namespace Aowis::Hydrology
#endif
