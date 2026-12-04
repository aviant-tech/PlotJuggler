#include "dataload_bin_log.h"
#include "drs_log_series.h"

#include <QApplication>
#include <QDialog>
#include <QFile>
#include <QFileInfo>
#include <QHeaderView>
#include <QRegularExpression>
#include <QTableWidget>
#include <QVBoxLayout>

#include <stdexcept>
#include <string_view>

using namespace PJ;

const std::vector<const char*>& DataLoadBinLog::compatibleFileExtensions() const
{
  static std::vector<const char*> extensions = { "log" };
  return extensions;
}

bool DataLoadBinLog::canReadFile(const QString& filename) const
{
  QFile file(filename);
  if (!file.open(QIODevice::ReadOnly))
  {
    return true;  // let the application report the unreadable file
  }
  // The first line is the firmware id: "<product> v<major>.<minor>.<patch>".
  static const QRegularExpression firmware_id("^[A-Za-z0-9_]+ v\\d+\\.\\d+\\.\\d+\\n$");
  return firmware_id.match(QString::fromLatin1(file.readLine(128))).hasMatch();
}

namespace
{
// Same shape as the "Message Logs" tab of the ULog loader.
void showLoggedMessages(const StringSeries& messages, const QString& log_name)
{
  auto* table = new QTableWidget(int(messages.size()), 2);
  table->setHorizontalHeaderLabels({ "Timestamp", "Message" });
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->verticalHeader()->hide();
  for (size_t row = 0; row < messages.size(); row++)
  {
    const auto& point = messages.at(row);
    const std::string_view text = messages.getString(point.y);
    table->setItem(int(row), 0, new QTableWidgetItem(QString::number(point.x, 'f', 5)));
    table->setItem(int(row), 1,
                   new QTableWidgetItem(QString::fromUtf8(text.data(), int(text.size()))));
  }
  table->resizeColumnToContents(0);
  table->horizontalHeader()->setStretchLastSection(true);

  QWidget* main_window = nullptr;
  for (QWidget* widget : qApp->topLevelWidgets())
  {
    if (widget->inherits("QMainWindow"))
    {
      main_window = widget;
    }
  }
  auto* dialog = new QDialog(main_window);
  dialog->setWindowTitle(QString("Logged messages - %1").arg(log_name));
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->resize(700, 500);
  auto* layout = new QVBoxLayout(dialog);
  layout->addWidget(table);
  dialog->show();
}
}  // namespace

bool DataLoadBinLog::readDataFromFile(FileLoadInfo* info, PlotDataMapRef& plot_data)
{
  QFile file(info->filename);
  if (!file.open(QIODevice::ReadOnly))
  {
    throw std::runtime_error("Binary log: cannot open " + info->filename.toStdString());
  }
  const QByteArray data = file.readAll();
  if (!drs::loadSeries(std::string_view(data.constData(), size_t(data.size())), "", 0.0, plot_data))
  {
    throw std::runtime_error("Binary log: only DRS parachute logs of firmware v2.9 or later "
                             "can be read, and this one starts with \"" +
                             data.left(data.indexOf('\n')).left(80).toStdString() + "\"");
  }

  // Free-form log messages are shown in their own window
  auto messages = plot_data.strings.find("text/text");
  if (messages != plot_data.strings.end() && messages->second.size() > 0)
  {
    showLoggedMessages(messages->second, QFileInfo(info->filename).fileName());
  }
  return true;
}
