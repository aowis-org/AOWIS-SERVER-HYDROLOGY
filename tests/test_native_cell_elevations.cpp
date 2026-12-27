#include "../src/service/native_cell_elevations.h"
#include <iostream>

using Aowis::Hydrology::Detail::nativeCellElevations;

static void require(bool condition)
{
    if (!condition) throw std::runtime_error("Native cell elevation regression");
}

int main()
{
    const std::atomic<bool> running{false};
    // Planar slope: each quad takes the planar elevation at its centre.
    std::vector<float> plane{0,2,4,6, 10,12,14,16, 20,22,24,26};
    nativeCellElevations(plane, 3, 2, running);
    require(plane == std::vector<float>{6,8,10,16,18,20});
    // A non-planar quad distinguishes the rendered NE-SW diagonal from
    // a bilinear mean or the alternative NW-SE diagonal.
    std::vector<float> saddle{0,6,12,0};
    nativeCellElevations(saddle, 1, 1, running);
    require(saddle == std::vector<float>{6});
    std::vector<float> flat(12, 72.25f);
    nativeCellElevations(flat, 3, 2, running);
    require(flat == std::vector<float>(6, 72.25f));
    std::vector<float> hole{0,1,2,3,std::numeric_limits<float>::quiet_NaN(),5};
    nativeCellElevations(hole, 2, 1, running);
    require(hole.size() == 2 && std::isnan(hole[0]) && std::isnan(hole[1]));
    bool rejected = false;
    try { nativeCellElevations(hole, 2, 1, running); }
    catch (const std::invalid_argument &) { rejected = true; }
    require(rejected);
    std::atomic<bool> cancelled{true};
    std::vector<float> vertices(4, 0);
    rejected = false;
    try { nativeCellElevations(vertices, 1, 1, cancelled); }
    catch (const std::runtime_error &) { rejected = true; }
    require(rejected);
    std::cout << "Native DEM quad elevations passed\n";
}
