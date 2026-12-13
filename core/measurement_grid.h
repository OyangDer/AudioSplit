#pragma once

#include <algorithm>
#include <vector>

namespace audiosplit {

struct MeasurementGrid {
    std::vector<double> main, sub, combined;
};

inline MeasurementGrid measurementGrid(double micSampleRate) {
    MeasurementGrid grid;
    grid.combined = {32, 40, 44, 48, 52, 56, 60, 65, 70, 75, 80, 85, 88,
                     95, 100, 115, 125, 135, 160, 190, 230, 280};
    grid.sub = grid.combined;
    grid.sub.insert(grid.sub.end(), {350, 450, 600, 900, 1500, 3000, 6000});
    grid.main = grid.sub;
    for (double hz : {1200., 2000., 2400., 4000., 5000., 7500., 9000., 10500., 12000.}) {
        if (hz < micSampleRate * 0.45) grid.main.push_back(hz);
    }
    std::sort(grid.main.begin(), grid.main.end());
    return grid;
}

} // namespace audiosplit
