#ifndef AOWIS_HYDROLOGY_STORAGE_PLACES_H
#define AOWIS_HYDROLOGY_STORAGE_PLACES_H

// Internal to the service translation units. Not installed. The rules are in
// docs/STORAGE_PLACES.md.
#include <aowis/hydrology/service.h>

#include "stored_elevations.h"

#include <QLockFile>

#include <chrono>

namespace Aowis::Hydrology
{
// A folder with storms and the terrain analyses they need. Nothing in it refers
// to another place. The first one is the output directory; without
// ServiceConfig::storage_places it is the only one and has no id.
struct AnalysisService::StoragePlace
{
    enum class State { Available, Missing, InUse, NotWritable };

    QString id; // the same as in the marker file of the folder
    QString name; // empty for the output directory until somebody names it
    QString directory;
    bool home = false;
    State state = State::Missing;
    QString used_by; // the computer, while InUse
    // Storms that are in another place as well and were left out here.
    int skipped_storms = 0;
    // The drive disappeared together with our lock file.
    bool lock_left_behind = false;
    std::shared_ptr<QLockFile> lock;
    std::shared_ptr<Internal::ElevationCache> cache; // while Available
};

// What has to be deleted because of a move. Written before files are copied:
// until it is decided the copy is deleted, afterwards the original.
struct AnalysisService::MoveRecord
{
    QString id;
    QString from;
    QString to;
    QStringList storms;
    QStringList jobs;
    bool decided = false;
};

// Storms that share terrain and therefore move together.
struct AnalysisService::StormGroup
{
    QString from;
    QStringList storms;
    QStringList jobs;
};

// The running move or the last one. Protected by move_mutex, except for
// cancelled, and for groups, which never change.
struct AnalysisService::StorageMove
{
    QString to;
    std::vector<StormGroup> groups;
    // Every storm of the place it comes from was asked for; empty otherwise.
    QString emptied_place;
    std::atomic<bool> cancelled {false};

    QString state = QStringLiteral("running");
    QString stage = QStringLiteral("waiting");
    QString storm;
    QString error;
    int storms_total = 0;
    int storms_moved = 0;
    // Bytes to copy and to read again for comparing.
    double work_total = 0.0;
    double work_done = 0.0;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
};

// Held while something begins that writes files of an analysis on request. Waits
// for the moment in which a moved analysis changes its folder.
struct AnalysisService::JobWriter
{
    JobWriter(const AnalysisService &service, const QString &id);
    ~JobWriter();
    JobWriter(const JobWriter &) = delete;
    JobWriter &operator=(const JobWriter &) = delete;

    const AnalysisService &service;
    const QString id;
};

namespace Internal
{
// The digest of an unchanged file that this process wrote or verified; empty
// if it is not known.
QString knownDigest(const QString &path);
void rememberFileDigest(const QString &path, const QString &sha256);
} // namespace Internal
} // namespace Aowis::Hydrology

#endif
