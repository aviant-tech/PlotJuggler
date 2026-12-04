#include "drs_log_series.h"

#include "drs_log.h"

#include <QString>

#include <cmath>
#include <map>
#include <set>
#include <utility>

using namespace PJ;

namespace drs
{
namespace
{
// String values cannot be plotted, so a string series also gets a numeric
// "<series>/bitmap" twin whose value is 1 << i for the i-th distinct value (in
// sorted order). The bit assignment is in the series' tooltip in the curve list.
// Series with more than 32 distinct values stay strings only.
void addBitmapSeries(const std::string& name, const StringSeries& strings,
                     PlotDataMapRef& plot_data)
{
  std::set<std::string> values;
  for (size_t i = 0; i < strings.size(); i++)
  {
    values.emplace(strings.getString(strings.at(i).y));
  }
  if (values.size() > 32)
  {
    return;
  }
  std::map<std::string_view, double> bit_of;
  QString legend;
  for (const std::string& value : values)
  {
    const double bit = std::ldexp(1.0, int(bit_of.size()));
    bit_of.emplace(value, bit);
    legend += QString("%1 = %2\n").arg(bit, 0, 'f', 0).arg(QString::fromStdString(value));
  }
  PlotData& bitmap = plot_data.getOrCreateNumeric(name + "/bitmap", strings.group());
  bitmap.setAttribute(PJ::TOOL_TIP, legend.trimmed());
  for (size_t i = 0; i < strings.size(); i++)
  {
    const auto& point = strings.at(i);
    bitmap.pushBack({ point.x, bit_of.at(strings.getString(point.y)) });
  }
}
}  // namespace

bool loadSeries(std::string_view data, const std::string& prefix, double time_offset,
                PlotDataMapRef& plot_data)
{
  // Topics and field names keep their addresses for the whole decode, so a
  // field's series is looked up by those two pointers, not by its name.
  using Key = std::pair<const char*, const char*>;
  std::map<Key, PlotData*> numeric;
  std::map<Key, StringSeries*> strings;

  const bool ok =
      forEachRecord(data, [&](double time_s, const char* topic, const std::vector<Field>& fields) {
        const double t = time_s + time_offset;
        for (const Field& field : fields)
        {
          const Key key{ topic, field.name.data() };
          if (field.is_text)
          {
            StringSeries*& series = strings[key];
            if (!series)
            {
              series =
                  &plot_data.getOrCreateStringSeries(prefix + topic + "/" + std::string(field.name),
                                                     plot_data.getOrCreateGroup(prefix + topic));
            }
            series->pushBack({ t, field.text });
          }
          else
          {
            PlotData*& series = numeric[key];
            if (!series)
            {
              series = &plot_data.getOrCreateNumeric(prefix + topic + "/" + std::string(field.name),
                                                     plot_data.getOrCreateGroup(prefix + topic));
            }
            series->pushBack({ t, field.value });
          }
        }
      });
  for (const auto& [key, series] : strings)
  {
    if (series->plotName() != prefix + "text/text")
    {
      addBitmapSeries(series->plotName(), *series, plot_data);
    }
  }
  return ok;
}
}  // namespace drs
