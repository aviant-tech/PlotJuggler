#pragma once

#include <string>
#include <string_view>

#include "PlotJuggler/plotdata.h"

// Turns a DRS parachute log (drs_log.h) into PlotJuggler series. Shared by the
// binary log loader and the FMS toolbox.
namespace drs
{
/// Every field of the log as series "<prefix><topic>/<field>", at DRS time +
/// time_offset. Text fields become string series, each but the free-form log
/// messages (text/text) with a plottable "/bitmap" twin. Returns false when the
/// data is not a DRS log of firmware v2.9 or later.
bool loadSeries(std::string_view data, const std::string& prefix, double time_offset,
                PJ::PlotDataMapRef& plot_data);
}  // namespace drs
