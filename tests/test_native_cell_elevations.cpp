#include "../src/service/native_cell_elevations.h"
#include <iostream>
#include <stdexcept>

using Aowis::Hydrology::Detail::nativeSampleRange;

static void require(bool condition)
{
    if (!condition) throw std::runtime_error("Native sample coverage regression");
}

int main()
{
    const auto range=nativeSampleRange(-2.8,1.9);
    require(range.first==-3 && range.last==2 && range.count()==6);
    const auto exact=nativeSampleRange(-2.0000000001,2.0000000001);
    require(exact.first==-2 && exact.last==2 && exact.count()==5);
    const auto tiny=nativeSampleRange(0.1,0.2);
    require(tiny.first==0 && tiny.last==1 && tiny.count()==2);
    std::cout << "Native DEM sample coverage passed\n";
}
