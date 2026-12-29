#include "calculation_estimate.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QSaveFile>
#include <QStorageInfo>

#include <algorithm>
#include <cmath>
#include <limits>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(Q_OS_MACOS)
#include <mach/mach.h>
#endif

namespace Aowis::Hydrology::Internal
{
namespace
{
constexpr double ReferenceCells = 16.0e6;
// Every step also takes a moment that does not depend on the size.
constexpr double FixedStepSeconds = 0.05;
// A small calculation says little about a large one: this many cells count
// as much as everything learned before.
constexpr double LearningCells = 4.0e6;

// Large grids no longer fit into the processor's caches, so each cell takes
// longer. Fitted to measurements between 16 and 144 million cells.
double slowdown(Step step, double cells)
{
    if (step == Step::FetchTerrain || step == Step::SaveTerrain) return 1.0;
    return std::clamp(1.0 + 0.5 * std::log10(std::max(1.0, cells) / ReferenceCells), 0.5, 2.0);
}

double stepCells(Step step, const CalculationSize &size)
{
    return step == Step::FetchTerrain ? double(size.sourceSamples()) * size.fetched_share
                                      : double(size.cells());
}

#if defined(Q_OS_LINUX)
double numberInFile(const QString &path)
{
    QFile file(path);
    bool valid = false;
    const double number = file.open(QIODevice::ReadOnly)
        ? QString::fromLatin1(file.readAll()).trimmed().toDouble(&valid) : 0.0;
    return valid ? number : -1.0;
}

double fieldInFile(const QString &path, const QByteArray &field)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return -1.0;
    for (const QByteArray &line : file.readAll().split('\n'))
        if (line.startsWith(field))
            return line.mid(field.size()).trimmed().split(' ').first().toDouble();
    return -1.0;
}
#endif
} // namespace

double requiredMemoryBytes(std::uint64_t cells)
{
    return FixedMemoryBytes + MemoryBytesPerCell * double(cells);
}

double requiredDiskBytes(std::uint64_t cells, bool in_chunks)
{
    return (in_chunks ? ChunksDiskBytesPerCell : DiskBytesPerCell) * double(cells);
}

double availableMemoryBytes()
{
#if defined(Q_OS_LINUX)
    const double system_kib = fieldInFile(QStringLiteral("/proc/meminfo"), "MemAvailable:");
    double available = system_kib > 0.0 ? system_kib * 1024.0 : 0.0;
    // A container can have less than the computer.
    const QString group = QStringLiteral("/sys/fs/cgroup/");
    const double limit = numberInFile(group + QStringLiteral("memory.max"));
    const double used = numberInFile(group + QStringLiteral("memory.current"));
    if (limit > 0.0 && used >= 0.0)
    {
        const double file_cache = std::max(0.0,
            fieldInFile(group + QStringLiteral("memory.stat"), "inactive_file "));
        const double in_group = std::max(1.0, limit - used + file_cache);
        available = available > 0.0 ? std::min(available, in_group) : in_group;
    }
    return available;
#elif defined(Q_OS_WIN)
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    return GlobalMemoryStatusEx(&memory) ? double(memory.ullAvailPhys) : 0.0;
#elif defined(Q_OS_MACOS)
    const mach_port_t host = mach_host_self();
    vm_size_t page_bytes = 0;
    vm_statistics64_data_t memory{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    const bool known = host_page_size(host, &page_bytes) == KERN_SUCCESS &&
        host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&memory),
                          &count) == KERN_SUCCESS;
    mach_port_deallocate(mach_task_self(), host);
    // Inactive pages are mostly files that can be read again.
    return known ? (double(memory.free_count) + double(memory.inactive_count)) * double(page_bytes) : 0.0;
#else
    return 0.0;
#endif
}

double availableDiskBytes(const QString &folder)
{
    const QStorageInfo storage(folder);
    return storage.isValid() ? double(std::max<qint64>(0, storage.bytesAvailable())) : 0.0;
}

void CalculationSpeed::load(const QString &file_path)
{
    QMutexLocker locker(&this->mutex);
    this->path = file_path;
    QFile file(file_path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > 65536) return;
    const QJsonArray saved = QJsonDocument::fromJson(file.readAll()).object()
        .value(QStringLiteral("nanoseconds_per_cell")).toArray();
    if (saved.size() != qsizetype(StepCount)) return;
    StepSeconds loaded{};
    for (std::size_t step = 0; step < StepCount; ++step)
    {
        loaded[step] = saved.at(qsizetype(step)).toDouble();
        if (!(loaded[step] > 0.0 && loaded[step] < 1.0e9)) return;
    }
    this->rates = loaded;
    this->learned = true;
}

bool CalculationSpeed::measured() const
{
    QMutexLocker locker(&this->mutex);
    return this->learned;
}

StepSeconds CalculationSpeed::estimate(const CalculationSize &size) const
{
    QMutexLocker locker(&this->mutex);
    StepSeconds seconds{};
    for (std::size_t index = 0; index < StepCount; ++index)
    {
        const Step step = Step(index);
        seconds[index] = FixedStepSeconds + 1.0e-9 * this->rates[index] *
            stepCells(step, size) * slowdown(step, double(size.cells()));
    }
    return seconds;
}

void CalculationSpeed::learn(const CalculationSize &size, const StepSeconds &seconds)
{
    if (size.cells() == 0) return;
    QMutexLocker locker(&this->mutex);
    for (std::size_t index = 0; index < StepCount; ++index)
    {
        const double working = seconds[index] - FixedStepSeconds;
        if (!(working > 0.0)) continue;
        const Step step = Step(index);
        const double cells = stepCells(step, size);
        if (!(cells > 0.0)) continue;
        const double rate = 1.0e9 * working / (cells * slowdown(step, double(size.cells())));
        const double weight = cells / (cells + LearningCells);
        this->rates[index] += weight * (rate - this->rates[index]);
        this->learned = true;
    }
    save();
}

void CalculationSpeed::save() const
{
    if (this->path.isEmpty() || !this->learned) return;
    QJsonArray saved;
    for (const double rate : this->rates) saved.append(rate);
    QSaveFile file(this->path);
    const QByteArray data = QJsonDocument(QJsonObject{
        {QStringLiteral("nanoseconds_per_cell"), saved}}).toJson(QJsonDocument::Compact);
    // Only an estimate is at stake, so a failure is no problem.
    if (file.open(QIODevice::WriteOnly) && file.write(data) == data.size()) file.commit();
}
} // namespace Aowis::Hydrology::Internal
