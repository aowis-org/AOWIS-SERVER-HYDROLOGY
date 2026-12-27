#ifndef AOWIS_HYDROLOGY_NATIVE_CELL_ELEVATIONS_H
#define AOWIS_HYDROLOGY_NATIVE_CELL_ELEVATIONS_H

#include <cmath>

namespace Aowis::Hydrology::Detail
{
// Inclusive source sample indices bracketing the requested axis interval.
// Values are in source sample steps relative to an authoritative sample.
// Never average, interpolate or shift the original elevations for analysis.
struct NativeSampleRange {
    double first;
    double last;
    double count() const { return last-first+1; }
};
inline NativeSampleRange nativeSampleRange(double lower, double upper)
{
    return {std::floor(lower+1e-8),std::ceil(upper-1e-8)};
}
}
#endif
