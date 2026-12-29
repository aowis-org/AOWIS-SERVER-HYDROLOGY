// Storage places: the folders in which storms are saved, and moving storms from
// one to another. docs/STORAGE_PLACES.md describes the behaviour.
//
// The list of the places is in the output directory, which is itself the first
// place and always there. Every other place has a marker file with its id: an
// empty mount point of a drive that is not connected is no storage place.
//
// A move copies into a hidden folder of the new place, compares, and only then
// lets the new place count. That moment is one write of the list of places,
// which has a record of the move. Whatever is on the wrong side afterwards, or
// after a crash, is deleted by settleMove().
#include "storage_places.h"

#include "calculation_estimate.h"
#include "storm_records.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMutexLocker>
#include <QSaveFile>
#include <QStorageInfo>
#include <QSysInfo>
#include <QThread>
#include <QUuid>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

#if defined(Q_OS_UNIX)
#include <fcntl.h>
#include <unistd.h>
#elif defined(Q_OS_WIN)
#include <io.h>
#endif

namespace Aowis::Hydrology
{
namespace
{
constexpr qsizetype MaximumPlaces = 32;
constexpr qsizetype MaximumNameLength = 128;
constexpr qint64 MaximumPlacesFileBytes = 16 * 1024 * 1024;
constexpr qint64 CopyBlockBytes = 1024 * 1024;
// Left free on the drive of the new place.
constexpr double ReservedBytes = 100.0e6;

const QString PlacesFile = QStringLiteral("storage-places.json");
const QString MarkerFile = QStringLiteral("aowis-storage-place.json");
const QString LockFile = QStringLiteral("in-use.lock");
const QString RememberedFolder = QStringLiteral("remembered-storms");
// What is made inside a folder that has other files.
const QString OwnFolder = QStringLiteral("aowis-storms");
const QString StagingPrefix = QStringLiteral(".moving-");
const QString StormsFolder = QStringLiteral("storms");
const QString Id = QStringLiteral("id");
const QString Name = QStringLiteral("name");
const QString Directory = QStringLiteral("directory");

[[noreturn]] void fail(const QString &problem)
{
    throw std::runtime_error(problem.toStdString());
}

void setError(QString *error, const std::exception &problem)
{
    if (error != nullptr) *error = QString::fromUtf8(problem.what());
}

QString newId()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

QJsonObject readObject(const QString &path, qint64 maximum)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > maximum) return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}

bool writeObject(const QString &path, const QJsonObject &object)
{
    const QByteArray data = QJsonDocument(object).toJson(QJsonDocument::Indented);
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
}

// The id in the marker file; empty without a readable one.
QString markedId(const QString &directory)
{
    const QJsonObject marker = readObject(QDir(directory).filePath(MarkerFile), 65536);
    return marker.value(QStringLiteral("format_version")).toInt() == 1
        ? marker.value(Id).toString() : QString();
}

QString canonical(const QString &directory)
{
    const QString path = QFileInfo(directory).canonicalFilePath();
    return path.isEmpty() ? QDir::cleanPath(directory) : path;
}

bool contains(const QString &directory, const QString &other)
{
    const QString parent = canonical(directory);
    const QString child = canonical(other);
    return child == parent || child.startsWith(parent.endsWith(QLatin1Char('/')) ? parent : parent + QLatin1Char('/'));
}

QString checkedName(const QJsonValue &value)
{
    const QString name = value.toString().trimmed();
    if (!value.isString() || name.isEmpty() || name.size() > MaximumNameLength ||
        std::any_of(name.cbegin(), name.cend(), [](QChar c) { return c.category() == QChar::Other_Control; }))
        throw std::invalid_argument("Invalid storage place name");
    return name;
}

QJsonArray toArray(const QStringList &list) { return QJsonArray::fromStringList(list); }

QStringList toList(const QJsonValue &value)
{
    QStringList list;
    for (const QJsonValue &entry : value.toArray()) list.append(entry.toString());
    return list;
}

struct SourceFile
{
    qint64 bytes = 0;
    QDateTime modified;
    bool operator==(const SourceFile &) const = default;
};

QMap<QString, SourceFile> filesIn(const QString &directory)
{
    QMap<QString, SourceFile> files;
    const QDir root(directory);
    QDirIterator iterator(directory, QDir::Files | QDir::Hidden | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (iterator.hasNext())
    {
        iterator.next();
        const QFileInfo info = iterator.fileInfo();
        files.insert(root.relativeFilePath(info.filePath()), {info.size(), info.lastModified()});
    }
    return files;
}

double bytesIn(const QString &directory)
{
    double bytes = 0.0;
    for (const SourceFile &file : filesIn(directory)) bytes += double(file.bytes);
    return bytes;
}

// The contents have to be on the drive, not on their way to it.
bool writeThrough(QFile &file)
{
    if (!file.flush()) return false;
#if defined(Q_OS_UNIX)
    return ::fsync(file.handle()) == 0;
#elif defined(Q_OS_WIN)
    return ::_commit(file.handle()) == 0;
#else
    return true;
#endif
}

// Names of new files and folders are on the drive afterwards. Not every file
// system can do this for folders, which is no reason to give up.
void writeFolderThrough(const QString &directory)
{
#if defined(Q_OS_UNIX)
    const int descriptor = ::open(QFile::encodeName(directory).constData(), O_RDONLY);
    if (descriptor < 0) return;
    (void)::fsync(descriptor);
    ::close(descriptor);
#else
    (void)directory;
#endif
}

std::filesystem::path nativePath(const QString &path)
{
    return std::filesystem::path(path.toStdU16String());
}

// Whether files can get a second name in the other folder, which needs the same
// file system. Then nothing has to be copied.
bool sharesFiles(const QString &from, const QString &to)
{
    const QString source = QDir(from).filePath(MarkerFile);
    const QString probe = QDir(to).filePath(StagingPrefix + newId());
    std::error_code problem;
    std::filesystem::create_hard_link(nativePath(source), nativePath(probe), problem);
    if (problem) return false;
    QFile::remove(probe);
    return true;
}

// Brings one folder to another place, also in several rounds if files are
// added meanwhile.
class FolderCopy
{
public:
    using Progress = std::function<void(const QString &stage, double bytes)>;

    // progress() is told about finished bytes and throws to stop.
    FolderCopy(const QString &source, const QString &target, bool share, Progress progress)
        : source(source), target(target), share(share), progress(std::move(progress)) {}

    // Whether there was something to do.
    bool update()
    {
        const QMap<QString, SourceFile> wanted = filesIn(this->source);
        bool changed = false;
        for (const QString &name : this->copied.keys())
            if (!wanted.contains(name))
            {
                QFile::remove(QDir(this->target).filePath(name));
                this->copied.remove(name);
                this->digests.remove(name);
            }
        for (QMap<QString, SourceFile>::const_iterator file = wanted.cbegin(); file != wanted.cend(); ++file)
        {
            if (this->copied.contains(file.key()) && this->copied.value(file.key()) == file.value()) continue;
            changed = true;
            const QString from = QDir(this->source).filePath(file.key());
            const QString to = QDir(this->target).filePath(file.key());
            if (!QDir().mkpath(QFileInfo(to).path()))
                fail(QStringLiteral("Cannot create a folder in the storage place"));
            if (!bring(from, to, file.key()))
            {
                // A temporary file that has got its final name; that one is
                // found in the next round.
                QFile::remove(to);
                continue;
            }
            this->copied.insert(file.key(), file.value());
        }
        return changed;
    }

    // So that large files need not be read again before they are shown.
    void rememberDigests(const QString &directory) const
    {
        for (QHash<QString, QString>::const_iterator file = this->digests.cbegin();
             file != this->digests.cend(); ++file)
            Internal::rememberFileDigest(QDir(directory).filePath(file.key()), file.value());
    }

    void writeFoldersThrough() const
    {
        writeFolderThrough(this->target);
        QDirIterator iterator(this->target, QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot,
                              QDirIterator::Subdirectories);
        while (iterator.hasNext()) writeFolderThrough(iterator.next());
    }

private:
    // False if the original has disappeared.
    bool bring(const QString &from, const QString &to, const QString &name)
    {
        QFile::remove(to);
        if (this->share)
        {
            const QString digest = Internal::knownDigest(from);
            std::error_code problem;
            std::filesystem::create_hard_link(nativePath(from), nativePath(to), problem);
            if (!problem)
            {
                // The second name changes the time stamp by which it is known.
                if (!digest.isEmpty()) Internal::rememberFileDigest(from, digest);
                this->digests.insert(name, digest);
                this->progress(QStringLiteral("copying"), 0.0);
                return true;
            }
            if (!QFileInfo::exists(from)) return false;
        }
        const std::optional<QByteArray> digest = copy(from, to);
        if (!digest) return false;
        if (readDigest(to) != *digest)
            fail(QStringLiteral("Cannot move the storm: the copy of %1 differs from the original")
                .arg(QFileInfo(from).fileName()));
        this->digests.insert(name, QString::fromLatin1(digest->toHex()));
        return true;
    }

    std::optional<QByteArray> copy(const QString &from, const QString &to) const
    {
        QFile input(from);
        if (!input.open(QIODevice::ReadOnly))
        {
            if (!QFileInfo::exists(from) && QFileInfo::exists(this->source)) return std::nullopt;
            fail(QStringLiteral("Cannot read %1: %2").arg(QFileInfo(from).fileName(), input.errorString()));
        }
        QFile output(to);
        const auto writeFailed = [&output, &to]()
        {
            fail(QStringLiteral("Cannot write %1 in the storage place: %2")
                .arg(QFileInfo(to).fileName(), output.errorString()));
        };
        if (!output.open(QIODevice::WriteOnly | QIODevice::Unbuffered)) writeFailed();
        QCryptographicHash hash(QCryptographicHash::Sha256);
        QByteArray block(CopyBlockBytes, '\0');
        const QByteArray zeros(CopyBlockBytes, '\0');
        qint64 position = 0;
        while (true)
        {
            const qint64 size = input.read(block.data(), block.size());
            if (size < 0)
                fail(QStringLiteral("Cannot read %1: %2").arg(QFileInfo(from).fileName(), input.errorString()));
            if (size == 0) break;
            hash.addData(QByteArrayView(block.constData(), qsizetype(size)));
            // Blocks of zeros take no space where the file system can do that.
            const bool hole = std::memcmp(block.constData(), zeros.constData(), std::size_t(size)) == 0;
            position += size;
            if (hole ? !output.seek(position) : output.write(block.constData(), size) != size) writeFailed();
            this->progress(QStringLiteral("copying"), double(size));
        }
        if (output.size() != position && !output.resize(position)) writeFailed();
        if (!writeThrough(output)) writeFailed();
#if defined(Q_OS_LINUX)
        // Otherwise reading it again would show the memory and not the drive.
        (void)::posix_fadvise(output.handle(), 0, 0, POSIX_FADV_DONTNEED);
#endif
        return hash.result();
    }

    QByteArray readDigest(const QString &path) const
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly | QIODevice::Unbuffered)) return {};
        QCryptographicHash hash(QCryptographicHash::Sha256);
        QByteArray block(CopyBlockBytes, '\0');
        while (true)
        {
            const qint64 size = file.read(block.data(), block.size());
            if (size < 0) return {};
            if (size == 0) return hash.result();
            hash.addData(QByteArrayView(block.constData(), qsizetype(size)));
            this->progress(QStringLiteral("verifying"), double(size));
        }
    }

    QString source;
    QString target;
    bool share = false;
    Progress progress;
    QMap<QString, SourceFile> copied;
    QHash<QString, QString> digests; // SHA-256 by name; empty if unknown
};

} // namespace

// --- Users of an analysis that changes its folder ----------------------------------

AnalysisService::JobWriter::JobWriter(const AnalysisService &service, const QString &id)
    : service(service), id(id)
{
    QMutexLocker locker(&service.job_switch_mutex);
    while (service.switching_jobs.contains(id)) service.job_switch_changed.wait(&service.job_switch_mutex);
    ++service.job_writers[id];
}

AnalysisService::JobWriter::~JobWriter()
{
    QMutexLocker locker(&this->service.job_switch_mutex);
    if (--this->service.job_writers[this->id] == 0) this->service.job_writers.remove(this->id);
}

bool AnalysisService::writingFiles(const QStringList &jobs) const
{
    const auto active = [&jobs](const auto &tasks)
    {
        return std::any_of(tasks.cbegin(), tasks.cend(), [&jobs](const auto &task)
        {
            return jobs.contains(task->analysis_id) &&
                (task->state == QStringLiteral("queued") || task->state == QStringLiteral("running") ||
                 task->state == QStringLiteral("cancel_requested"));
        });
    };
    {
        QMutexLocker locker(&this->coupled_tasks_mutex);
        if (active(this->coupled_tasks)) return true;
    }
    return writingDerivedFiles(jobs);
}

// --- The list of places ------------------------------------------------------------

bool AnalysisService::loadPlaces(QString *error)
{
    const QSharedPointer<StoragePlace> home = QSharedPointer<StoragePlace>::create();
    home->directory = this->config.output_directory;
    home->home = true;
    QList<QSharedPointer<StoragePlace>> found{home};
    QString active;
    std::vector<MoveRecord> records;
    if (this->config.storage_places)
    {
        const QString path = QDir(this->config.output_directory).filePath(PlacesFile);
        const QJsonObject saved = readObject(path, MaximumPlacesFileBytes);
        if (QFileInfo::exists(path) && saved.value(QStringLiteral("format_version")).toInt() != 1)
        {
            // Not overwritten: it may be of a newer version, or worth repairing.
            if (error != nullptr)
                *error = QStringLiteral("Cannot read the list of storage places: %1").arg(path);
            return false;
        }
        home->id = markedId(home->directory);
        if (home->id.isEmpty())
        {
            home->id = newId();
            if (!writeObject(QDir(home->directory).filePath(MarkerFile),
                             {{QStringLiteral("format_version"), 1}, {Id, home->id}}))
            {
                if (error != nullptr) *error = QStringLiteral("Cannot write to the hydrology output directory");
                return false;
            }
        }
        home->name = saved.value(QStringLiteral("home_name")).toString();
        for (const QJsonValue &value : saved.value(QStringLiteral("places")).toArray())
        {
            const QJsonObject entry = value.toObject();
            const QSharedPointer<StoragePlace> place = QSharedPointer<StoragePlace>::create();
            place->id = entry.value(Id).toString();
            place->name = entry.value(Name).toString();
            place->directory = entry.value(Directory).toString();
            if (!QUuid(place->id).isNull() && place->id != home->id && !place->directory.isEmpty())
                found.append(place);
        }
        active = saved.value(QStringLiteral("active")).toString();
        for (const QJsonValue &value : saved.value(QStringLiteral("moves")).toArray())
        {
            const QJsonObject entry = value.toObject();
            records.push_back({entry.value(Id).toString(), entry.value(QStringLiteral("from")).toString(),
                               entry.value(QStringLiteral("to")).toString(),
                               toList(entry.value(StormsFolder)), toList(entry.value(QStringLiteral("jobs"))),
                               entry.value(QStringLiteral("decided")).toBool()});
        }
    }
    if (std::none_of(found.cbegin(), found.cend(),
                     [&active](const QSharedPointer<StoragePlace> &place) { return place->id == active; }))
        active = home->id;
    QMutexLocker locker(&this->places_mutex);
    this->places = found;
    this->active_place = active;
    this->move_records = std::move(records);
    return true;
}

bool AnalysisService::savePlaces() const
{
    QMutexLocker locker(&this->places_mutex);
    QJsonArray list;
    QString home_name;
    for (const QSharedPointer<StoragePlace> &place : this->places)
    {
        if (place->home) home_name = place->name;
        else list.append(QJsonObject{{Id, place->id}, {Name, place->name}, {Directory, place->directory}});
    }
    QJsonArray moves;
    for (const MoveRecord &record : this->move_records)
        moves.append(QJsonObject{{Id, record.id}, {QStringLiteral("from"), record.from},
            {QStringLiteral("to"), record.to}, {StormsFolder, toArray(record.storms)},
            {QStringLiteral("jobs"), toArray(record.jobs)}, {QStringLiteral("decided"), record.decided}});
    return writeObject(QDir(this->config.output_directory).filePath(PlacesFile),
        {{QStringLiteral("format_version"), 1}, {QStringLiteral("active"), this->active_place},
         {QStringLiteral("home_name"), home_name}, {QStringLiteral("places"), list},
         {QStringLiteral("moves"), moves}});
}

QList<QSharedPointer<AnalysisService::StoragePlace>> AnalysisService::allPlaces() const
{
    QMutexLocker locker(&this->places_mutex);
    return this->places;
}

QSharedPointer<AnalysisService::StoragePlace> AnalysisService::storagePlace(const QString &place_id) const
{
    QMutexLocker locker(&this->places_mutex);
    for (const QSharedPointer<StoragePlace> &place : this->places)
        if (place->id == place_id) return place;
    return {};
}

QString AnalysisService::placeDirectory(const QString &place_id) const
{
    const QSharedPointer<StoragePlace> place = storagePlace(place_id);
    QMutexLocker locker(&this->places_mutex);
    return place ? place->directory : QString();
}

QString AnalysisService::placeName(const QString &place_id) const
{
    const QSharedPointer<StoragePlace> place = storagePlace(place_id);
    QMutexLocker locker(&this->places_mutex);
    return place ? place->name : QString();
}

bool AnalysisService::placeAvailable(const QString &place_id) const
{
    const QSharedPointer<StoragePlace> place = storagePlace(place_id);
    QMutexLocker locker(&this->places_mutex);
    return place && place->state == StoragePlace::State::Available;
}

bool AnalysisService::placePresent(const QString &place_id) const
{
    const QSharedPointer<StoragePlace> place = storagePlace(place_id);
    return place && placeAvailable(place_id) &&
        (place->home || markedId(placeDirectory(place_id)) == place_id);
}

void AnalysisService::requirePlace(const QString &place_id) const
{
    if (placePresent(place_id)) return;
    const QString name = placeName(place_id);
    fail(QStringLiteral("Storage place not available: %1").arg(name.isEmpty() ? placeDirectory(place_id) : name));
}

std::shared_ptr<Internal::ElevationCache> AnalysisService::placeCache(const QString &place_id) const
{
    const QSharedPointer<StoragePlace> place = storagePlace(place_id);
    QMutexLocker locker(&this->places_mutex);
    return place ? place->cache : nullptr;
}

std::vector<std::shared_ptr<Internal::ElevationCache>> AnalysisService::elevationCaches() const
{
    QMutexLocker locker(&this->places_mutex);
    std::vector<std::shared_ptr<Internal::ElevationCache>> caches;
    for (const QSharedPointer<StoragePlace> &place : this->places)
        if (place->cache) caches.push_back(place->cache);
    return caches;
}

QString AnalysisService::jobPlace(const QString &id) const
{
    QMutexLocker locker(&this->places_mutex);
    const QHash<QString, JobPlace>::const_iterator found = this->job_places.constFind(id);
    return found != this->job_places.cend() ? found->place_id
        : this->places.isEmpty() ? QString() : this->places.first()->id;
}

void AnalysisService::setJobPlace(const QString &id, const QString &place_id)
{
    const QString directory = placeDirectory(place_id);
    QMutexLocker locker(&this->places_mutex);
    if (this->places.first()->id == place_id) this->job_places.remove(id);
    else this->job_places.insert(id, {place_id, directory});
}

QString AnalysisService::rememberedStormPath(const QString &place_id, const QString &storm_id) const
{
    const QSharedPointer<StoragePlace> place = storagePlace(place_id);
    return !place || place->home ? QString() : QDir(this->config.output_directory).filePath(
        RememberedFolder + QLatin1Char('/') + place_id + QLatin1Char('/') + storm_id + QStringLiteral(".json"));
}

// --- Drives that come and go ----------------------------------------------------------

void AnalysisService::openPlace(const QSharedPointer<StoragePlace> &place)
{
    using State = StoragePlace::State;
    const auto setState = [this, &place](State state)
    {
        QMutexLocker locker(&this->places_mutex);
        place->state = state;
    };
    const QString directory = placeDirectory(place->id);
    if (!place->home)
    {
        State state = State::Available;
        if (markedId(directory) != place->id) state = State::Missing;
        else
        {
            const QString path = QDir(directory).filePath(LockFile);
            if (place->lock_left_behind) QFile::remove(path);
            const std::shared_ptr<QLockFile> lock = std::make_shared<QLockFile>(path);
            // Only a lock whose application is gone may be taken over.
            lock->setStaleLockTime(0);
            if (lock->tryLock(0))
            {
                place->lock_left_behind = false;
                place->lock = lock;
            }
            else if (lock->error() == QLockFile::LockFailedError)
            {
                qint64 process = 0;
                QString computer, application;
                (void)lock->getLockInfo(&process, &computer, &application);
                QMutexLocker locker(&this->places_mutex);
                place->used_by = computer;
                state = State::InUse;
            }
            else state = State::NotWritable;
        }
        if (state != State::Available)
        {
            setState(state);
            bool known = false;
            {
                QMutexLocker locker(&this->storms_mutex);
                known = std::any_of(this->storm_map.cbegin(), this->storm_map.cend(),
                    [&place](const QSharedPointer<Storm> &storm) { return storm->place_id == place->id; });
            }
            if (!known) restoreStorms(place);
            return;
        }
    }
    const std::shared_ptr<Internal::ElevationCache> cache = std::make_shared<Internal::ElevationCache>(
        QDir(directory).filePath(QStringLiteral("elevation-cache")), this->config.elevation_cache_bytes);
    {
        QMutexLocker locker(&this->places_mutex);
        place->cache = cache;
        place->used_by.clear();
        place->state = State::Available;
    }
    if (this->config.storage_places) settleMoves();
    restoreJobs(directory, place->id);
    restoreStorms(place);
    this->verification_workers.start([this]() { verifyRestoredArtifacts(); });
}

void AnalysisService::closePlace(const QSharedPointer<StoragePlace> &place, bool files_gone)
{
    {
        QMutexLocker locker(&this->move_mutex);
        if (this->storage_move && this->storage_move->state == QStringLiteral("running") &&
            (this->storage_move->to == place->id ||
             std::any_of(this->storage_move->groups.cbegin(), this->storage_move->groups.cend(),
                [&place](const StormGroup &group) { return group.from == place->id; })))
            this->storage_move->cancelled.store(true);
    }
    QMutexLocker locker(&this->storms_mutex);
    for (const QSharedPointer<Storm> &storm : std::as_const(this->storm_map))
        if (storm->place_id == place->id && storm->run)
        {
            storm->run->cancelled.store(true);
            storm->run.reset();
        }
    {
        QMutexLocker places_locker(&this->places_mutex);
        place->state = StoragePlace::State::Missing;
        place->cache.reset();
    }
    forgetCompletedJobs(place->id);
    place->lock_left_behind = files_gone && place->lock;
    place->lock.reset();
}

void AnalysisService::refreshStoragePlaces()
{
    if (!this->config.storage_places || !this->place_changes_mutex.tryLock()) return;
    for (const QSharedPointer<StoragePlace> &place : allPlaces())
    {
        if (place->home) continue;
        const bool present = markedId(placeDirectory(place->id)) == place->id;
        if (placeAvailable(place->id))
        {
            if (!present) closePlace(place, true);
            continue;
        }
        if (!present)
        {
            QMutexLocker locker(&this->places_mutex);
            place->state = StoragePlace::State::Missing;
            continue;
        }
        // What was going on when the drive disappeared has to end first.
        bool busy = false;
        {
            QMutexLocker locker(&this->storms_mutex);
            busy = this->active_storm_run && this->active_storm_run->place_id == place->id;
        }
        {
            QMutexLocker locker(&this->move_mutex);
            busy = busy || (this->storage_move && this->storage_move->state == QStringLiteral("running"));
        }
        if (!busy) openPlace(place);
    }
    this->place_changes_mutex.unlock();
}

QJsonObject AnalysisService::storagePlaceJson(const StoragePlace &place, bool active,
                                              const QJsonArray &storms, double bytes) const
{
    using State = StoragePlace::State;
    const bool available = place.state == State::Available;
    const QString problem = available ? QString()
        : place.state == State::InUse ? QStringLiteral("in_use")
        : place.state == State::NotWritable ? QStringLiteral("not_writable") : QStringLiteral("missing");
    const QStorageInfo drive(available ? place.directory : QString());
    const auto known = [&drive, available](qint64 value)
    {
        return available && drive.isValid() ? QJsonValue(double(value)) : QJsonValue(QJsonValue::Null);
    };
    return QJsonObject{
        {Id, place.id}, {Name, place.name}, {Directory, place.directory},
        {QStringLiteral("home"), place.home}, {QStringLiteral("active"), active},
        {QStringLiteral("available"), available},
        {QStringLiteral("problem"), problem},
        {QStringLiteral("used_by"), place.used_by},
        {QStringLiteral("free_bytes"), known(drive.bytesAvailable())},
        {QStringLiteral("total_bytes"), known(drive.bytesTotal())},
        {QStringLiteral("bytes"), available ? QJsonValue(bytes) : QJsonValue(QJsonValue::Null)},
        {QStringLiteral("elevation_cache_bytes"), place.cache ? double(place.cache->bytes()) : 0.0},
        {QStringLiteral("skipped_storms"), place.skipped_storms},
        {StormsFolder, storms}};
}

QJsonObject AnalysisService::storagePlaces()
{
    refreshStoragePlaces();
    struct Entry
    {
        QString id, name, place;
        QStringList group, jobs;
    };
    std::vector<Entry> entries;
    {
        QMutexLocker locker(&this->storms_mutex);
        for (const StormGroup &group : stormGroupsLocked(this->storm_map.keys()))
            for (const QString &id : group.storms)
                entries.push_back({id, this->storm_map.value(id)->name, group.from, group.storms, group.jobs});
    }
    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b)
    {
        const int order = QString::compare(a.name, b.name, Qt::CaseInsensitive);
        return order != 0 ? order < 0 : a.id < b.id;
    });
    // Outside the lock: the drive may have to start first.
    QHash<QString, double> job_bytes;
    QHash<QString, double> place_bytes;
    for (const Entry &entry : entries)
        for (const QString &job : entry.jobs)
            if (!job_bytes.contains(job))
            {
                const double bytes = placeAvailable(entry.place) ? bytesIn(jobDirectory(job)) : 0.0;
                job_bytes.insert(job, bytes);
                place_bytes[entry.place] += bytes;
            }
    QHash<QString, QJsonArray> storms;
    for (const Entry &entry : entries)
    {
        double bytes = 0.0;
        for (const QString &job : entry.jobs) bytes += job_bytes.value(job);
        QStringList others = entry.group;
        others.removeAll(entry.id);
        storms[entry.place].append(QJsonObject{{Id, entry.id}, {Name, entry.name},
            {QStringLiteral("bytes"), bytes}, {QStringLiteral("moves_with"), toArray(others)}});
    }
    QJsonArray list;
    QMutexLocker locker(&this->places_mutex);
    for (const QSharedPointer<StoragePlace> &place : this->places)
        list.append(storagePlaceJson(*place, place->id == this->active_place, storms.value(place->id),
                                     place_bytes.value(place->id)));
    return QJsonObject{{QStringLiteral("places"), list}};
}

// --- Changing the list --------------------------------------------------------------------

QJsonObject AnalysisService::addStoragePlace(const QJsonObject &request, QString *error)
{
    if (error != nullptr) error->clear();
    try
    {
        for (const QString &field : request.keys())
            if (field != Name && field != Directory)
                fail(QStringLiteral("Invalid storage place field: %1").arg(field));
        const QString chosen = QDir::cleanPath(request.value(Directory).toString());
        if (!request.value(Directory).isString() || !QDir::isAbsolutePath(chosen) || !QFileInfo(chosen).isDir())
            throw std::invalid_argument("Invalid storage place folder: it does not exist");
        QMutexLocker changes(&this->place_changes_mutex);

        // Between other files a folder of its own keeps them apart.
        const auto used = [](const QString &folder)
        {
            return !markedId(folder).isEmpty() ||
                !QDir(QDir(folder).filePath(StormsFolder)).entryList({QStringLiteral("*.json")}, QDir::Files).isEmpty();
        };
        const bool own_folder = !used(chosen) &&
            !QDir(chosen).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        const QString directory = own_folder ? QDir(chosen).filePath(OwnFolder) : chosen;
        QString id = markedId(directory);
        QSharedPointer<StoragePlace> known;
        for (const QSharedPointer<StoragePlace> &place : allPlaces())
        {
            const QString name = place->name.isEmpty() ? place->directory : place->name;
            if (canonical(place->directory) == canonical(directory) && placePresent(place->id))
                fail(QStringLiteral("Storage place is in the list already: %1").arg(name));
            if (!id.isEmpty() && place->id == id) known = place;
            else if (contains(place->directory, directory) || contains(directory, place->directory))
                fail(QStringLiteral("Storage place would share a folder with another one: %1").arg(name));
        }
        if (known && placePresent(known->id))
            fail(QStringLiteral("Storage place is a copy of another one: %1")
                .arg(known->name.isEmpty() ? known->directory : known->name));
        const QString name = request.contains(Name) ? checkedName(request.value(Name)) : QString();
        if (known)
        {
            // The drive has got another path.
            if (placeAvailable(known->id)) closePlace(known, true);
            QMutexLocker locker(&this->places_mutex);
            known->directory = directory;
            known->lock_left_behind = false;
            if (!name.isEmpty()) known->name = name;
        }
        else
        {
            if (allPlaces().size() >= MaximumPlaces) throw std::invalid_argument("Too many storage places");
            if (!QDir().mkpath(directory)) fail(QStringLiteral("Cannot write to the folder: %1").arg(directory));
            if (id.isEmpty())
            {
                id = newId();
                if (!writeObject(QDir(directory).filePath(MarkerFile),
                                 {{QStringLiteral("format_version"), 1}, {Id, id}}))
                    fail(QStringLiteral("Cannot write to the folder: %1").arg(directory));
            }
            known = QSharedPointer<StoragePlace>::create();
            known->id = id;
            known->directory = directory;
            const QString folder = QFileInfo(chosen).fileName();
            known->name = !name.isEmpty() ? name : (folder.isEmpty() ? chosen : folder).left(MaximumNameLength);
            QMutexLocker locker(&this->places_mutex);
            this->places.append(known);
        }
        openPlace(known);
        if (!placeAvailable(id))
        {
            const bool in_use = known->state == StoragePlace::State::InUse;
            const QString used_by = known->used_by;
            {
                QMutexLocker storms_locker(&this->storms_mutex);
                this->storm_map.removeIf([&id](const std::pair<const QString &, QSharedPointer<Storm> &> &entry)
                {
                    return entry.second->place_id == id;
                });
                QMutexLocker locker(&this->places_mutex);
                this->places.removeAll(known);
            }
            fail(in_use ? QStringLiteral("Storage place is in use by AOWIS on %1. If it is not, delete the file %2")
                              .arg(used_by, QDir(directory).filePath(LockFile))
                        : QStringLiteral("Cannot write to the folder: %1").arg(directory));
        }
        if (!savePlaces()) qWarning("The list of storage places could not be saved");
        for (const QJsonValue &place : storagePlaces().value(QStringLiteral("places")).toArray())
            if (place.toObject().value(Id) == id) return place.toObject();
        return {};
    }
    catch (const std::exception &problem) { setError(error, problem); }
    return {};
}

QJsonObject AnalysisService::changeStoragePlace(const QString &place_id, const QJsonObject &changes,
                                                QString *error)
{
    if (error != nullptr) error->clear();
    try
    {
        const QString active = QStringLiteral("active");
        for (const QString &field : changes.keys())
            if (field != Name && field != active)
                fail(QStringLiteral("Invalid storage place field: %1").arg(field));
        if (changes.contains(active) && changes.value(active) != QJsonValue(true))
            throw std::invalid_argument("Invalid storage place: make another one active instead");
        const QString name = changes.contains(Name) ? checkedName(changes.value(Name)) : QString();
        {
            QMutexLocker locker(&this->place_changes_mutex);
            const QSharedPointer<StoragePlace> place = storagePlace(place_id);
            if (!place) throw std::invalid_argument("Unknown storage place");
            if (changes.contains(active)) requirePlace(place_id);
            QString old_name, old_active;
            {
                QMutexLocker places_locker(&this->places_mutex);
                old_name = place->name;
                old_active = this->active_place;
                if (!name.isEmpty()) place->name = name;
                if (changes.contains(active)) this->active_place = place_id;
            }
            if (!savePlaces())
            {
                QMutexLocker places_locker(&this->places_mutex);
                place->name = old_name;
                this->active_place = old_active;
                fail(QStringLiteral("Cannot save the list of storage places"));
            }
        }
        for (const QJsonValue &place : storagePlaces().value(QStringLiteral("places")).toArray())
            if (place.toObject().value(Id) == place_id) return place.toObject();
        return {};
    }
    catch (const std::exception &problem) { setError(error, problem); }
    return {};
}

bool AnalysisService::removeStoragePlace(const QString &place_id, QString *error)
{
    if (error != nullptr) error->clear();
    try
    {
        QMutexLocker changes(&this->place_changes_mutex);
        const QSharedPointer<StoragePlace> place = storagePlace(place_id);
        if (!place) throw std::invalid_argument("Unknown storage place");
        if (place->home) fail(QStringLiteral("Storage place cannot be removed: AOWIS keeps its own files there"));
        {
            QMutexLocker locker(&this->places_mutex);
            if (this->active_place == place_id)
                fail(QStringLiteral("Storage place is active; make another one active first"));
        }
        {
            QMutexLocker locker(&this->storms_mutex);
            bool busy = this->active_storm_run && this->active_storm_run->place_id == place_id;
            for (const QSharedPointer<Storm> &storm : std::as_const(this->storm_map))
                busy = busy || (storm->place_id == place_id && storm->run);
            QMutexLocker move_locker(&this->move_mutex);
            busy = busy || (this->storage_move && this->storage_move->state == QStringLiteral("running"));
            if (busy) fail(QStringLiteral("Storage place is busy; wait for calculations and moves to end"));
        }
        closePlace(place, false);
        {
            QMutexLocker locker(&this->storms_mutex);
            this->storm_map.removeIf([&place_id](const std::pair<const QString &, QSharedPointer<Storm> &> &entry)
            {
                return entry.second->place_id == place_id;
            });
        }
        // Its own copies of the settings, not the files of the place.
        QDir(QFileInfo(rememberedStormPath(place_id, QStringLiteral("-"))).path()).removeRecursively();
        {
            QMutexLocker locker(&this->places_mutex);
            this->places.removeAll(place);
        }
        if (!savePlaces()) fail(QStringLiteral("Cannot save the list of storage places"));
        return true;
    }
    catch (const std::exception &problem) { setError(error, problem); }
    return false;
}

// --- Moving -----------------------------------------------------------------------------------

std::vector<AnalysisService::StormGroup> AnalysisService::stormGroupsLocked(const QStringList &storm_ids) const
{
    const auto jobsOf = [](const Storm &storm)
    {
        QStringList jobs{storm.terrain_job_id, storm.result.value(QStringLiteral("job_id")).toString()};
        jobs.removeAll(QString());
        jobs.removeDuplicates();
        return jobs;
    };
    QHash<QString, QStringList> users;
    for (const QSharedPointer<Storm> &storm : this->storm_map)
        for (const QString &job : jobsOf(*storm)) users[job].append(storm->id);
    std::vector<StormGroup> groups;
    QSet<QString> grouped;
    for (const QString &first : storm_ids)
    {
        if (grouped.contains(first)) continue;
        StormGroup group;
        group.from = this->storm_map.value(first)->place_id;
        QStringList waiting{first};
        while (!waiting.isEmpty())
        {
            const QString id = waiting.takeLast();
            if (grouped.contains(id)) continue;
            grouped.insert(id);
            group.storms.append(id);
            for (const QString &job : jobsOf(*this->storm_map.value(id)))
                if (!group.jobs.contains(job))
                {
                    group.jobs.append(job);
                    waiting += users.value(job);
                }
        }
        groups.push_back(std::move(group));
    }
    return groups;
}

QJsonObject AnalysisService::moveStorms(const QJsonObject &request, QString *error)
{
    if (error != nullptr) error->clear();
    try
    {
        const QString to = request.value(QStringLiteral("to")).toString();
        const QString from = request.value(QStringLiteral("from")).toString();
        if (from.isEmpty() == !request.contains(StormsFolder))
            throw std::invalid_argument("Invalid storage move: name either storms or the place they are in");
        refreshStoragePlaces();
        // Keeps the places as they are until the move is known to everybody.
        QMutexLocker changes(&this->place_changes_mutex);
        if (!storagePlace(to) || (!from.isEmpty() && !storagePlace(from)))
            throw std::invalid_argument("Unknown storage place");
        requirePlace(to);
        const QSharedPointer<StorageMove> move = QSharedPointer<StorageMove>::create();
        move->to = to;
        move->emptied_place = from;
        QMutexLocker locker(&this->storms_mutex);
        {
            QMutexLocker move_locker(&this->move_mutex);
            if (this->storage_move && this->storage_move->state == QStringLiteral("running"))
                fail(QStringLiteral("Storage move is running already; one at a time"));
        }
        QStringList wanted = toList(request.value(StormsFolder));
        if (!from.isEmpty())
            for (const QSharedPointer<Storm> &storm : std::as_const(this->storm_map))
                if (storm->place_id == from) wanted.append(storm->id);
        for (const QString &id : std::as_const(wanted))
            if (!this->storm_map.contains(id)) throw std::invalid_argument("Unknown storm");
        for (StormGroup &group : stormGroupsLocked(wanted))
        {
            if (group.from == to) continue;
            requirePlace(group.from);
            for (const QString &id : std::as_const(group.storms))
                if (this->storm_map.value(id)->run)
                    fail(QStringLiteral("Storage move not possible while a storm is being calculated: %1")
                        .arg(this->storm_map.value(id)->name));
            move->storms_total += int(group.storms.size());
            move->groups.push_back(std::move(group));
        }
        if (move->groups.empty())
            throw std::invalid_argument("Invalid storage move: there is nothing to move");
        // Say so now rather than after half of it.
        double copied = 0.0;
        for (const StormGroup &group : move->groups)
            if (!sharesFiles(placeDirectory(group.from), placeDirectory(to)))
                for (const QString &job : group.jobs) copied += bytesIn(jobDirectory(job));
        const double available = Internal::availableDiskBytes(placeDirectory(to));
        if (available > 0.0 && copied > 0.0 && copied + ReservedBytes > available)
            fail(QStringLiteral("Storage place has too little space: %1 GB needed, %2 GB free")
                .arg((copied + ReservedBytes) / 1.0e9, 0, 'f', 1).arg(available / 1.0e9, 0, 'f', 1));
        move->work_total = 2.0 * copied;
        for (const StormGroup &group : move->groups)
        {
            for (const QString &id : group.storms) this->moving_storms.insert(id);
            for (const QString &id : group.jobs) this->moving_jobs.insert(id);
        }
        {
            QMutexLocker move_locker(&this->move_mutex);
            this->storage_move = move;
        }
        this->move_workers.start([this, move]() { runStorageMove(move); });
        return storageMove();
    }
    catch (const std::exception &problem) { setError(error, problem); }
    return {};
}

QJsonObject AnalysisService::storageMove() const
{
    QMutexLocker locker(&this->move_mutex);
    if (!this->storage_move) return QJsonObject{{QStringLiteral("state"), QStringLiteral("idle")}};
    const StorageMove &move = *this->storage_move;
    const bool running = move.state == QStringLiteral("running");
    const double share = move.work_total > 0.0 ? std::clamp(move.work_done / move.work_total, 0.0, 1.0)
        : double(move.storms_moved) / std::max(1, move.storms_total);
    const double elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - move.started).count();
    return QJsonObject{
        {QStringLiteral("state"), move.state},
        {QStringLiteral("stage"), running ? move.stage : QString()},
        {QStringLiteral("to"), move.to}, {QStringLiteral("from"), move.emptied_place},
        {QStringLiteral("storm"), move.storm}, {QStringLiteral("error"), move.error},
        {QStringLiteral("storms_total"), move.storms_total},
        {QStringLiteral("storms_moved"), move.storms_moved},
        {QStringLiteral("progress"), running ? share : 1.0},
        {QStringLiteral("remaining_seconds"), running && share > 0.02 && elapsed > 2.0
            ? QJsonValue(elapsed * (1.0 - share) / share) : QJsonValue(QJsonValue::Null)}};
}

bool AnalysisService::cancelStorageMove(QString *error)
{
    if (error != nullptr) error->clear();
    QMutexLocker locker(&this->move_mutex);
    if (!this->storage_move || this->storage_move->state != QStringLiteral("running"))
    {
        if (error != nullptr) *error = QStringLiteral("No active storage move");
        return false;
    }
    this->storage_move->cancelled.store(true);
    return true;
}

void AnalysisService::runStorageMove(const QSharedPointer<StorageMove> &move)
{
    QString problem;
    try
    {
        for (const StormGroup &group : move->groups)
        {
            if (move->cancelled.load()) break;
            moveGroup(move, group);
        }
    }
    catch (const std::exception &failure) { problem = QString::fromUtf8(failure.what()); }
    {
        QMutexLocker locker(&this->storms_mutex);
        this->moving_storms.clear();
        this->moving_jobs.clear();
    }
    bool active = false;
    {
        QMutexLocker locker(&this->places_mutex);
        active = move->emptied_place == this->active_place;
    }
    // Its elevations only make later calculations there faster.
    const std::shared_ptr<Internal::ElevationCache> cache =
        move->emptied_place.isEmpty() || active || move->cancelled.load() || !problem.isEmpty()
            ? nullptr : placeCache(move->emptied_place);
    if (cache) cache->shrinkTo(0);
    QMutexLocker locker(&this->move_mutex);
    // Everything can have arrived just before it was canceled.
    move->state = move->storms_moved == move->storms_total ? QStringLiteral("completed")
        : move->cancelled.load() ? QStringLiteral("canceled") : QStringLiteral("failed");
    if (move->state == QStringLiteral("failed")) move->error = problem;
}

void AnalysisService::moveGroup(const QSharedPointer<StorageMove> &move, const StormGroup &group)
{
    const auto progress = [this, &move](const QString &stage, double bytes)
    {
        if (move->cancelled.load()) throw std::runtime_error("Storage move canceled");
        QMutexLocker locker(&this->move_mutex);
        move->stage = stage;
        move->work_done += bytes;
    };
    {
        QMutexLocker locker(&this->storms_mutex);
        const QSharedPointer<Storm> storm = this->storm_map.value(group.storms.first());
        QMutexLocker move_locker(&this->move_mutex);
        if (storm) move->storm = storm->name;
    }
    // Files that are still being verified after a start would be read twice.
    const auto verifying = [this, &group]()
    {
        return std::any_of(group.jobs.cbegin(), group.jobs.cend(), [this](const QString &id)
        {
            return job(id).value(QStringLiteral("artifact_verification")).toString() == QStringLiteral("pending");
        });
    };
    while (verifying())
    {
        progress(QStringLiteral("waiting"), 0.0);
        QThread::msleep(100);
    }
    requirePlace(group.from);
    requirePlace(move->to);
    const QDir source(placeDirectory(group.from));
    const QDir target(placeDirectory(move->to));
    // What an earlier move could not delete would be mistaken for this one.
    settleMoves();
    {
        QMutexLocker locker(&this->places_mutex);
        for (const MoveRecord &left : this->move_records)
            if ((left.decided ? left.from : left.to) == move->to &&
                std::any_of(left.storms.cbegin(), left.storms.cend(),
                            [&group](const QString &id) { return group.storms.contains(id); }))
                fail(QStringLiteral("Storage place still contains files of an earlier move that cannot be deleted"));
    }
    for (const QString &id : group.jobs)
        if (QFileInfo::exists(target.filePath(id)))
            fail(QStringLiteral("Storage place contains files of the storm already: %1").arg(target.filePath(id)));
    for (const QString &id : group.storms)
        if (QFileInfo::exists(target.filePath(StormsFolder + QLatin1Char('/') + id + QStringLiteral(".json"))))
            fail(QStringLiteral("Storage place contains the storm already"));

    MoveRecord record{newId(), group.from, move->to, group.storms, group.jobs, false};
    const auto keepRecord = [this](const MoveRecord &kept)
    {
        std::vector<MoveRecord> before;
        {
            QMutexLocker locker(&this->places_mutex);
            before = this->move_records;
            std::erase_if(this->move_records, [&kept](const MoveRecord &other) { return other.id == kept.id; });
            this->move_records.push_back(kept);
        }
        if (savePlaces()) return true;
        // Nothing may be deleted because of something that is not in the file.
        QMutexLocker locker(&this->places_mutex);
        this->move_records = before;
        return false;
    };
    std::vector<std::function<bool()>> unused;
    std::vector<std::pair<QString, FolderCopy>> folders;
    const QStringList switched = group.jobs;
    const auto endSwitch = [this, &switched]()
    {
        QMutexLocker locker(&this->job_switch_mutex);
        for (const QString &id : switched) this->switching_jobs.remove(id);
        this->job_switch_changed.wakeAll();
    };
    const auto beginSwitch = [this, &switched, &endSwitch]()
    {
        {
            QMutexLocker locker(&this->job_switch_mutex);
            for (const QString &id : switched)
                if (this->job_writers.contains(id)) return false;
            for (const QString &id : switched) this->switching_jobs.insert(id);
        }
        // Whatever has begun is listed by now.
        if (!writingFiles(switched)) return true;
        endSwitch();
        return false;
    };
    bool switching = false;
    try
    {
        if (!keepRecord(record)) fail(QStringLiteral("Cannot save the list of storage places"));
        const bool share = sharesFiles(source.path(), target.path());
        const QDir staging(target.filePath(StagingPrefix + record.id));
        if (!QDir().mkpath(staging.path()) || !QDir().mkpath(target.filePath(StormsFolder)))
            fail(QStringLiteral("Cannot write to the storage place"));
        for (const QString &id : group.jobs)
            if (QFileInfo::exists(source.filePath(id)))
                folders.emplace_back(id, FolderCopy(source.filePath(id), staging.filePath(id), share, progress));
        const auto update = [&folders]()
        {
            bool changed = false;
            for (std::pair<QString, FolderCopy> &folder : folders) changed = folder.second.update() || changed;
            return changed;
        };
        // Until nothing was added while the last round was copied. Only that
        // round keeps others waiting.
        while (true)
        {
            (void)update();
            if (beginSwitch()) break;
            progress(QStringLiteral("waiting"), 0.0);
            QThread::msleep(100);
        }
        switching = true;
        (void)update();
        for (const std::pair<QString, FolderCopy> &folder : folders) folder.second.writeFoldersThrough();
        progress(QStringLiteral("finishing"), 0.0);

        QMutexLocker locker(&this->storms_mutex);
        requirePlace(move->to);
        for (const std::pair<QString, FolderCopy> &folder : folders)
        {
            if (!QDir().rename(staging.filePath(folder.first), target.filePath(folder.first)))
                fail(QStringLiteral("Cannot write to the storage place"));
            folder.second.rememberDigests(target.filePath(folder.first));
        }
        (void)QDir().rmdir(staging.path());
        std::vector<std::pair<QSharedPointer<Storm>, Storm>> moved;
        for (const QString &id : group.storms)
        {
            const QSharedPointer<Storm> storm = this->storm_map.value(id);
            if (!storm) fail(QStringLiteral("Storage move lost a storm"));
            Storm changed = *storm;
            changed.place_id = move->to;
            if (!saveStormLocked(changed)) fail(QStringLiteral("Cannot write to the storage place"));
            moved.emplace_back(storm, changed);
        }
        writeFolderThrough(target.filePath(StormsFolder));
        writeFolderThrough(target.path());
        // The moment from which on the new place counts.
        record.decided = true;
        if (!keepRecord(record)) fail(QStringLiteral("Cannot save the list of storage places"));
        for (const QString &id : group.jobs)
        {
            setJobPlace(id, move->to);
            unused.push_back(replaceJob(id));
            this->moving_jobs.remove(id);
        }
        for (const auto &[storm, changed] : moved)
        {
            const QString remembered = rememberedStormPath(storm->place_id, storm->id);
            if (!remembered.isEmpty()) QFile::remove(remembered);
            *storm = changed;
            this->moving_storms.remove(storm->id);
        }
        QMutexLocker move_locker(&this->move_mutex);
        move->storms_moved += int(group.storms.size());
    }
    catch (...)
    {
        if (switching) endSwitch();
        settleMoves();
        throw;
    }
    endSwitch();
    // Somebody may still be reading the original files. After a stop here, the
    // next start deletes them.
    while (!std::all_of(unused.cbegin(), unused.cend(), [](const auto &done) { return done(); }))
    {
        if (this->stopping.load()) return;
        QThread::msleep(20);
    }
    settleMoves();
    // Losing their second name has changed the time stamps again.
    for (const std::pair<QString, FolderCopy> &folder : folders)
        folder.second.rememberDigests(target.filePath(folder.first));
}

void AnalysisService::settleMoves()
{
    std::vector<MoveRecord> records;
    {
        QMutexLocker locker(&this->places_mutex);
        records = this->move_records;
    }
    for (const MoveRecord &record : records)
    {
        if (!settleMove(record)) continue;
        QMutexLocker locker(&this->places_mutex);
        std::erase_if(this->move_records, [&record](const MoveRecord &other) { return other.id == record.id; });
        locker.unlock();
        if (!savePlaces()) qWarning("The list of storage places could not be saved");
    }
}

bool AnalysisService::settleMove(const MoveRecord &record)
{
    // Nothing but names that this service has given itself.
    const auto valid = [](const QString &id) { return !QUuid(id).isNull() && !id.contains(QLatin1Char('/')); };
    if (!valid(record.id) || !std::all_of(record.storms.cbegin(), record.storms.cend(), valid) ||
        !std::all_of(record.jobs.cbegin(), record.jobs.cend(), valid)) return true;
    const QString place_id = record.decided ? record.from : record.to;
    for (const QString &id : record.storms)
    {
        const QString remembered = rememberedStormPath(place_id, id);
        if (!remembered.isEmpty()) QFile::remove(remembered);
    }
    if (!placePresent(place_id)) return false;
    const QDir folder(placeDirectory(place_id));
    bool done = true;
    // The storms first: without them the rest is only a leftover.
    for (const QString &id : record.storms)
    {
        const QString path = folder.filePath(StormsFolder + QLatin1Char('/') + id + QStringLiteral(".json"));
        done = (!QFileInfo::exists(path) || QFile::remove(path)) && done;
    }
    if (!done) return false;
    QStringList names = record.jobs;
    if (!record.decided) names.append(StagingPrefix + record.id);
    for (const QString &name : std::as_const(names))
        done = (!QFileInfo::exists(folder.filePath(name)) || QDir(folder.filePath(name)).removeRecursively()) && done;
    return done;
}
} // namespace Aowis::Hydrology
