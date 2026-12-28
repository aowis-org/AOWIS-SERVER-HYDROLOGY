#ifndef AOWIS_HYDROLOGY_SCENARIO_PIN_H
#define AOWIS_HYDROLOGY_SCENARIO_PIN_H

// Internal to the service translation units. Not installed.
#include <aowis/hydrology/service.h>

namespace Aowis::Hydrology
{
// Keeps the files of one rainfall scenario on disk while they are read or
// written. Throws "Unknown rainfall scenario UUID" when the scenario has been
// retired. The last pin of a retired scenario deletes its directory. The caller
// also holds the terrain job, whose directory contains the scenario.
struct AnalysisService::ScenarioPin
{
    ScenarioPin(const AnalysisService &service, const QString &id, const QString &scenario_uuid);
    ~ScenarioPin();
    ScenarioPin(const ScenarioPin &) = delete;
    ScenarioPin &operator=(const ScenarioPin &) = delete;

    const AnalysisService &service;
    const QString id;
    const QString scenario_uuid;
    const QString key;
};

namespace Internal
{
// Request checks shared by rainfall scenarios and saved storms; both throw
// std::invalid_argument.
void validateRainfallEvent(const QJsonObject &request);
std::vector<GeographicPolygon> parseRainfallArea(const QJsonObject &request);
} // namespace Internal
} // namespace Aowis::Hydrology

#endif
