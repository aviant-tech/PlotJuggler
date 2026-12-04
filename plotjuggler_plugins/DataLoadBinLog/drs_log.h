#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Decoder for the binary .log files of the DRS parachute (firmware v2.9 and
// later). The format was reverse engineered from the vendor's log parser
// (SW_040200_log-parser), and this decoder gives the same values. Topic and
// field names are the vendor parser's CSV file and column names, except
// mavlink, whose event-specific fields are "<event name>/<field>" instead of
// one text "info" column. Plain C++, without Qt.
namespace drs
{
struct Field
{
  std::string_view name;  // valid until forEachRecord returns
  double value = 0.0;
  std::string text;  // for text fields; UTF-8
  bool is_text = false;
};

/// Calls on_record(seconds since DRS boot, topic, fields) for every record.
/// Like the vendor parser, bytes that cannot be a record are skipped one at a
/// time. Returns false when the data is not a log this decoder understands.
using RecordCallback =
    std::function<void(double time_s, const char* topic, const std::vector<Field>& fields)>;
bool forEachRecord(std::string_view data, const RecordCallback& on_record);

/// Seconds to add to a DRS log time to get PX4 boot time, the ULog's time
/// axis: the median of time_boot_ms - DRS time over the flight controller's
/// SYSTEM_TIME messages. None when the log has none.
std::optional<double> px4BootOffset(std::string_view data);
}  // namespace drs
