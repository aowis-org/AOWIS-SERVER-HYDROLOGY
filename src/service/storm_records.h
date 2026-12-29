#ifndef AOWIS_HYDROLOGY_STORM_RECORDS_H
#define AOWIS_HYDROLOGY_STORM_RECORDS_H

// Internal to the service translation units. Not installed.
#include <aowis/hydrology/service.h>

#include "calculation_estimate.h"

#include <chrono>

namespace Aowis::Hydrology
{
// One calculation of a snapshot of the settings. It belongs to its storm until
// it finishes, is canceled or is replaced; afterwards it only cleans up.
struct AnalysisService::StormRun
{
    QString storm_id;
    QString place_id;
    QJsonObject settings;
    bool allow_chunks = false;
    bool in_chunks = false;
    QString stage = QStringLiteral("queued");
    QString job_id;
    QString scenario_id;
    std::atomic<bool> cancelled {false};
    std::chrono::steady_clock::time_point started {};
    std::chrono::steady_clock::time_point stage_started {};
    // What was expected at the start, and how long the stages really took.
    Internal::CalculationSize size;
    Internal::StepSeconds expected {};
    Internal::StepSeconds taken {};
};

struct AnalysisService::Storm
{
    QString id;
    // The storage place with its files.
    QString place_id;
    QString project_id;
    QString name;
    QString created_at;
    QString updated_at;
    // geometry, depth_mm, duration_seconds, effective_runoff_fraction,
    // grid_mode and, for the requested grid, resolution_m. A native grid of
    // joined samples also has grid_coarsening.
    QJsonObject settings;
    // Why the last calculation failed; cleared by the next one or by an edit.
    QString error;
    // Empty, or job_id, scenario_id, the settings used and outcome details.
    QJsonObject result;
    // Terrain finished for this storm. Kept after a failure for the next try.
    QString terrain_job_id;
    QSharedPointer<StormRun> run;
};
} // namespace Aowis::Hydrology

#endif
