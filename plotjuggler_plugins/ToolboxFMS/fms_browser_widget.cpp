#include "fms_browser_widget.h"
#include "drs_log.h"
#include "drs_log_series.h"
#ifdef FMS_WINCH_LOG
#include "winch_log.h"
#endif

#include <QCheckBox>
#include <QDebug>
#include <QComboBox>
#include <QDate>
#include <QDateEdit>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QSplitter>
#include <QTreeWidget>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>

#include <algorithm>
#include <cstring>
#include <string_view>
#include <vector>

namespace
{
constexpr int FIELDS_PER_REQUEST = 50;
// Field count alone is a poor batch size: within one flight log the per-series
// sample count spans more than an order of magnitude, and since the tree groups
// same-dataset fields together, a hot dataset fills whole batches with its
// longest series. The download is only done when that straggler is, so cap the
// estimated payload too, using the sample counts from ulog-info.
//
// 32 MB rather than something tighter because each request costs ~0.37 s of
// server load and round trip: simulated on flight 9761 (2919 series, 691 MB),
// a 32 MB cap takes 23.7 s against 26.7 s uncapped, while an 8 MB cap turns
// 73 batches into 124 and ends up slower at 27.8 s. The tail matters more the
// more connections there are - the same cap is worth 33% at 8 connections.
// PJS1 size: float64 timestamp + float64 value. PJS2 shares timestamps and
// keeps native dtypes, so this is an upper bound there, which is the safe
// side for both the batch cap and the progress weights.
constexpr qint64 BYTES_PER_SAMPLE = 16;
constexpr qint64 MAX_BATCH_BYTES = 32 * 1024 * 1024;
// The FMS server answers 500 once the request URL passes ~3.6 kB, so cap the
// query too: field specs vary in length, and 50 long ones would overshoot.
constexpr int MAX_QUERY_CHARS = 1800;
// One connection tops out around 4 MB/s against FMS while the link has plenty
// of headroom, so keep several batches in flight: measured 4.2 MB/s on one
// connection against 12.7 MB/s across four.
//
// Simulated on flight 9761 (2919 series, 691 MB) with the 32 MB cap and gzip,
// the whole download takes 23.7 s at four connections and 12.6 s at eight.
//
// Qt's HTTP/1.1 connection cache is per QNetworkAccessManager and, as of Qt 5,
// holds six channels per host, so the last two batches of eight may sit queued
// inside Qt rather than on the wire. That shows up in the log as a batch whose
// time is long but whose rate is low, since the timer starts when we hand the
// request over. If it does, a second manager to round-robin across is the way
// out, not a bigger number here.
constexpr int MAX_CONCURRENT_REQUESTS = 8;
// Resolution of the progress bar; the weights behind it are bytes, far too
// many for a QProgressBar's int range on a long flight.
constexpr int PROGRESS_STEPS = 1000;
// Hardcoded on purpose. The deep link carries only a flight id, so a crafted
// plotjuggler://fms/flight/... URL cannot point this plugin - and the API token
// it sends - at somebody else's server.
constexpr const char* FMS_SERVER = "https://fms.aviant.no";

// Width in bytes of a numpy dtype string such as "<f4" or "|u1".
int dtypeSize(const QString& dtype)
{
  return dtype.mid(2).toInt();
}

// Widen `count` little-endian values of numpy dtype `dtype` to double. The
// payload is not necessarily aligned, so copy before use. False for a dtype
// the server never sends.
bool widenValues(const char* bytes, const QString& dtype, int count, std::vector<double>& out)
{
  auto widen = [&](auto tag) {
    using T = decltype(tag);
    std::vector<T> raw(static_cast<size_t>(count));
    std::memcpy(raw.data(), bytes, sizeof(T) * size_t(count));
    out.assign(raw.begin(), raw.end());
  };
  if (dtype == "<f8")
    widen(double{});
  else if (dtype == "<f4")
    widen(float{});
  else if (dtype == "<i8")
    widen(qint64{});
  else if (dtype == "<u8")
    widen(quint64{});
  else if (dtype == "<i4")
    widen(qint32{});
  else if (dtype == "<u4")
    widen(quint32{});
  else if (dtype == "<i2")
    widen(qint16{});
  else if (dtype == "<u2")
    widen(quint16{});
  else if (dtype == "|i1")
    widen(qint8{});
  else if (dtype == "|u1" || dtype == "|b1")
    widen(quint8{});
  else
    return false;
  return true;
}
}  // namespace

FmsBrowserWidget::FmsBrowserWidget(QWidget* parent) : QWidget(parent)
{
  _network = new QNetworkAccessManager(this);

  QSettings settings;
  QString default_token = qEnvironmentVariable("FMS_API_TOKEN");
  if (default_token.isEmpty())
  {
    default_token = settings.value("ToolboxFMS/token").toString();
  }

  _token_edit = new QLineEdit(default_token, this);
  _token_edit->setEchoMode(QLineEdit::Password);
  _token_edit->setPlaceholderText("FMS API token (or set FMS_API_TOKEN)");

  _aircraft_combo = new QComboBox(this);
  _aircraft_combo->addItem("Any aircraft", 0);

  _date_after_check = new QCheckBox("From:", this);
  _date_after_check->setChecked(true);
  _date_after_edit = new QDateEdit(QDate::currentDate().addDays(-30), this);
  _date_after_edit->setCalendarPopup(true);
  _date_after_edit->setDisplayFormat("yyyy-MM-dd");

  _date_before_check = new QCheckBox("To:", this);
  _date_before_edit = new QDateEdit(QDate::currentDate(), this);
  _date_before_edit->setCalendarPopup(true);
  _date_before_edit->setDisplayFormat("yyyy-MM-dd");
  _date_before_edit->setEnabled(false);

  _oneliner_edit = new QLineEdit(this);
  _oneliner_edit->setPlaceholderText("Oneliner contains...");

  _flight_id_edit = new QLineEdit(this);
  _flight_id_edit->setPlaceholderText("Flight ID");
  _flight_id_edit->setToolTip("Look up a single flight by ID; ignores the other filters");

  _ground_tests_check = new QCheckBox("Hide ground tests", this);

  _filter_edit = new QLineEdit(this);
  _filter_edit->setPlaceholderText("Extra filters, e.g. px4_version=1.14&payload=1");
  _filter_edit->setToolTip("Raw query filters, same syntax as check_remote_flights --filter.\n"
                           "Appended to the form above.");

  _search_button = new QPushButton("Search", this);

  _flight_list = new QListWidget(this);
  _flight_list->setSelectionMode(QAbstractItemView::SingleSelection);

  _parameters_check = new QCheckBox("Import parameters", this);
  _parameters_check->setChecked(true);
  _prefix_check = new QCheckBox("Prefix series with flight ID", this);

  _download_all_button = new QPushButton("Download all", this);
  _cancel_button = new QPushButton("Cancel", this);
  _cancel_button->setEnabled(false);
  _download_all_button->setEnabled(false);
  _download_all_button->setToolTip("Download every series of this flight");
  auto* close_button = new QPushButton("Close", this);

  _status_label = new QLabel(this);
  _progress_bar = new QProgressBar(this);
  _progress_bar->setRange(0, PROGRESS_STEPS);
  _progress_bar->setTextVisible(true);
  _progress_bar->hide();
  _status_label->setWordWrap(true);

  auto* token_row = new QHBoxLayout();
  token_row->addWidget(new QLabel("Token:", this));
  token_row->addWidget(_token_edit, 1);

  auto* dates_row = new QHBoxLayout();
  dates_row->addWidget(_date_after_check);
  dates_row->addWidget(_date_after_edit, 1);
  dates_row->addWidget(_date_before_check);
  dates_row->addWidget(_date_before_edit, 1);

  auto* id_row = new QHBoxLayout();
  id_row->addWidget(_flight_id_edit, 1);
  id_row->addWidget(_ground_tests_check);

  auto* filter_form = new QFormLayout();
  filter_form->setContentsMargins(0, 0, 0, 0);
  filter_form->addRow("Aircraft:", _aircraft_combo);
  filter_form->addRow("Date:", dates_row);
  filter_form->addRow("Text:", _oneliner_edit);
  filter_form->addRow("Flight:", id_row);
  filter_form->addRow("More:", _filter_edit);

  auto* filter_row = new QHBoxLayout();
  filter_row->addStretch(1);
  filter_row->addWidget(_search_button);

  auto* options_row = new QHBoxLayout();
  options_row->addWidget(_parameters_check);
  options_row->addWidget(_prefix_check);

  auto* buttons_row = new QHBoxLayout();
  buttons_row->addStretch(1);
  buttons_row->addWidget(_download_all_button);
  buttons_row->addWidget(_cancel_button);
  buttons_row->addWidget(close_button);

  auto* main_layout = new QVBoxLayout(this);
  main_layout->addLayout(token_row);
  main_layout->addLayout(filter_form);
  main_layout->addLayout(filter_row);
  main_layout->addWidget(_flight_list, 1);
  main_layout->addLayout(options_row);
  main_layout->addLayout(buttons_row);
  main_layout->addWidget(_progress_bar);
  main_layout->addWidget(_status_label);

  connect(_search_button, &QPushButton::clicked, this, &FmsBrowserWidget::searchFlights);
  connect(_filter_edit, &QLineEdit::returnPressed, this, &FmsBrowserWidget::searchFlights);
  connect(_oneliner_edit, &QLineEdit::returnPressed, this, &FmsBrowserWidget::searchFlights);
  connect(_flight_id_edit, &QLineEdit::returnPressed, this, &FmsBrowserWidget::searchFlights);
  connect(_date_after_check, &QCheckBox::toggled, _date_after_edit, &QWidget::setEnabled);
  connect(_date_before_check, &QCheckBox::toggled, _date_before_edit, &QWidget::setEnabled);
  connect(_flight_list, &QListWidget::itemSelectionChanged, this,
          &FmsBrowserWidget::onFlightSelected);
  // Double-click: open the flight and get out of the way. Selecting it starts
  // the ulog-info request (if it is not the current flight already) and the
  // curve list fills in when that lands, whether the panel is showing or not.
  connect(_flight_list, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
    _flight_list->setCurrentItem(item);
    emit closed();
  });
  connect(_download_all_button, &QPushButton::clicked, this, &FmsBrowserWidget::downloadAll);
  connect(_cancel_button, &QPushButton::clicked, this, &FmsBrowserWidget::cancelDownload);
  connect(close_button, &QPushButton::clicked, this, [this]() { emit closed(); });
}

void FmsBrowserWidget::onShow()
{
  if (_flight_list->count() == 0 && !_link_in_progress)
  {
    searchFlights();
  }
}

void FmsBrowserWidget::openFlightFromLink(const QString& flight_id)
{
  _link_in_progress = true;
  _flight_id_edit->setText(flight_id);
  if (_token_edit->text().trimmed().isEmpty())
  {
    // Nothing can be fetched without a token, and the panel is the only place
    // to type one. Once typed, Search runs the flight-id filter as usual.
    setStatus("Enter the FMS API token to open flight " + flight_id, true);
    // setStatus() raised the panel and dropped the flag; keep it so the flight
    // still downloads in full once the token is typed and Search is pressed.
    _link_in_progress = true;
    return;
  }
  searchFlights();
}

QNetworkReply* FmsBrowserWidget::apiGet(const QString& path_and_query)
{
  QNetworkRequest request(QUrl(QString(FMS_SERVER) + path_and_query));
  request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                       QNetworkRequest::NoLessSafeRedirectPolicy);
  // Deliberately NOT setting Accept-Encoding. Qt adds "gzip, deflate" itself
  // and only then sets autoDecompress on the request, so asking for gzip by
  // hand gets the compressed bytes handed back undecoded - which reads as a
  // corrupt payload, not as an error.
  const QString token = _token_edit->text().trimmed();
  if (!token.isEmpty())
  {
    request.setRawHeader("Authorization", ("Token " + token).toUtf8());
  }
  return _network->get(request);
}

void FmsBrowserWidget::searchFlights()
{
  QSettings settings;
  settings.setValue("ToolboxFMS/token", _token_edit->text().trimmed());

  setStatus("Fetching flights...");
  _search_button->setEnabled(false);

  if (!_aircraft_names.empty())
  {
    requestFlightList();
    return;
  }
  // resolve aircraft ids to names once, like check_remote_flights does
  QNetworkReply* reply = apiGet("/api/flight/help/");
  connect(reply, &QNetworkReply::finished, this, [this, reply]() {
    reply->deleteLater();
    if (reply->error() == QNetworkReply::NoError)
    {
      const QJsonObject aircraft =
          QJsonDocument::fromJson(reply->readAll()).object()["aircraft"].toObject();
      for (auto it = aircraft.begin(); it != aircraft.end(); ++it)
      {
        _aircraft_names[it.key().toInt()] = it.value().toString();
      }
      populateAircraftCombo();
    }
    requestFlightList();
  });
}

void FmsBrowserWidget::populateAircraftCombo()
{
  const int selected = _aircraft_combo->currentData().toInt();
  _aircraft_combo->clear();
  _aircraft_combo->addItem("Any aircraft", 0);
  for (const auto& [id, name] : _aircraft_names)
  {
    _aircraft_combo->addItem(name, id);
  }
  const int index = _aircraft_combo->findData(selected);
  _aircraft_combo->setCurrentIndex(index >= 0 ? index : 0);
}

QString FmsBrowserWidget::buildFilterQuery() const
{
  QStringList terms;
  // An explicit flight ID is a lookup, not a filter: everything else would
  // only narrow a single-flight result.
  const QString flight_id = _flight_id_edit->text().trimmed();
  if (!flight_id.isEmpty())
  {
    terms << "id=" + QString::fromUtf8(QUrl::toPercentEncoding(flight_id));
  }
  else
  {
    const int aircraft_id = _aircraft_combo->currentData().toInt();
    if (aircraft_id > 0)
    {
      terms << QString("aircraft=%1").arg(aircraft_id);
    }
    if (_date_after_check->isChecked())
    {
      terms << "date_after=" + _date_after_edit->date().toString(Qt::ISODate);
    }
    if (_date_before_check->isChecked())
    {
      terms << "date_before=" + _date_before_edit->date().toString(Qt::ISODate);
    }
    const QString oneliner = _oneliner_edit->text().trimmed();
    if (!oneliner.isEmpty())
    {
      terms << "oneliner=" + QString::fromUtf8(QUrl::toPercentEncoding(oneliner));
    }
    if (_ground_tests_check->isChecked())
    {
      terms << "hide_ground_tests=1";
    }
  }
  const QString extra = _filter_edit->text().trimmed();
  if (!extra.isEmpty())
  {
    terms << extra;
  }
  terms << "no_page=1";
  return terms.join("&");
}

void FmsBrowserWidget::requestFlightList()
{
  QNetworkReply* reply = apiGet("/api/flight/?" + buildFilterQuery());
  connect(reply, &QNetworkReply::finished, this, [this, reply]() {
    reply->deleteLater();
    _search_button->setEnabled(true);
    if (reply->error() != QNetworkReply::NoError)
    {
      setStatus("Flight list error: " + reply->errorString() + " " +
                    QString::fromUtf8(reply->readAll().left(200)),
                true);
      return;
    }
    populateFlightList(reply->readAll());
  });
}

void FmsBrowserWidget::populateFlightList(const QByteArray& flights_json)
{
  const QJsonDocument doc = QJsonDocument::fromJson(flights_json);
  QJsonArray flights = doc.isArray() ? doc.array() : doc.object()["results"].toArray();

  _flight_list->clear();
  _all_specs.clear();
  updateLoadButton();

  for (const QJsonValue& value : flights)
  {
    const QJsonObject flight = value.toObject();
    const int id = flight["id"].toInt();
    const QString start_time = flight["start_time"].toString().left(16).replace("T", " ");
    auto aircraft_it = _aircraft_names.find(flight["aircraft"].toInt());
    const QString aircraft =
        aircraft_it != _aircraft_names.end() ? aircraft_it->second : QString("?");
    auto* item = new QListWidgetItem(QString("%1  %2  %3: %4").arg(flight["name"].toString(),
                                                                   start_time, aircraft,
                                                                   flight["oneliner"].toString()),
                                     _flight_list);
    item->setData(Qt::UserRole, id);
    item->setToolTip(QString("Flight %1").arg(id));
  }
  // No flight for a deep link's id is a dead end the user has to see.
  setStatus(QString("%1 flight(s) found").arg(flights.size()),
            flights.isEmpty() && _link_in_progress);

  if (flights.size() == 1)
  {
    _flight_list->setCurrentRow(0);
  }
}

void FmsBrowserWidget::onFlightSelected()
{
  auto* item = _flight_list->currentItem();
  if (!item)
  {
    return;
  }
  _current_flight_id = item->data(Qt::UserRole).toInt();
  _loaded_specs.clear();
  _parameters_imported = false;
  _all_specs.clear();
  updateLoadButton();
  setStatus(QString("Fetching ULog info for flight %1...").arg(_current_flight_id));

  const int requested_flight_id = _current_flight_id;
  QNetworkReply* reply =
      apiGet(QString("/api/analysis/flights/%1/ulog-info/").arg(_current_flight_id));
  connect(reply, &QNetworkReply::finished, this, [this, reply, requested_flight_id]() {
    reply->deleteLater();
    if (requested_flight_id != _current_flight_id)
    {
      return;  // user already selected another flight
    }
    if (reply->error() != QNetworkReply::NoError)
    {
      setStatus("ULog info error: " + reply->errorString() + " " +
                    QString::fromUtf8(reply->readAll().left(200)),
                true);
      return;
    }
    populateFieldTree(reply->readAll());
  });
}

void FmsBrowserWidget::populateFieldTree(const QByteArray& info_json)
{
  const QJsonObject info = QJsonDocument::fromJson(info_json).object();
  const QJsonArray datasets = info["datasets"].toArray();

  _instance_count.clear();
  _sample_counts.clear();
  for (const QJsonValue& value : datasets)
  {
    const QJsonObject dataset = value.toObject();
    const QString name = dataset["name"].toString();
    _instance_count[name] += 1;
    _sample_counts[QString("%1_%2").arg(name).arg(dataset["multi_id"].toInt())] =
        dataset["sample_count"].toVariant().toLongLong();
  }

  _parameters.clear();
  const QJsonObject parameters = info["parameters"].toObject();
  for (auto it = parameters.begin(); it != parameters.end(); ++it)
  {
    _parameters[it.key()] = it.value().toDouble();
  }
  _log_start_time_s = info["start_timestamp_s"].toDouble();

  _all_specs.clear();
  _spec_by_series.clear();
  _specs_by_topic.clear();
  _requested_specs.clear();
  _reported_percent.clear();
  _payload_bytes.clear();
  for (const QJsonValue& value : datasets)
  {
    const QJsonObject dataset = value.toObject();
    const QString name = dataset["name"].toString();
    const int multi_id = dataset["multi_id"].toInt();
    const QString topic = topicLabel(name, multi_id);

    const QJsonArray fields = dataset["fields"].toArray();
    const qint64 samples = dataset["sample_count"].toVariant().toLongLong();
    // PJS2 sends the topic's int64 timestamps once; spread them over its fields
    const qint64 timestamp_share = 8 * samples / std::max<qint64>(1, fields.size() - 1);
    for (const QJsonValue& field_value : fields)
    {
      const QJsonObject field = field_value.toObject();
      const QString field_name = field["name"].toString();
      const QString type = field["type"].toString();
      if (field_name == "timestamp" || type == "char")
      {
        continue;  // timestamps come with every series; char fields can't be plotted
      }
      const int item_size = (type == "double" || type.endsWith("64_t")) ? 8 :
                            (type == "float" || type.endsWith("32_t"))  ? 4 :
                            type.endsWith("16_t")                       ? 2 :
                                                                          1;
      const QString spec = QString("%1_%2.%3").arg(name).arg(multi_id).arg(field_name);
      _all_specs.append(spec);
      _spec_by_series[seriesName(name, multi_id, field_name)] = spec;
      _specs_by_topic[topic].append(spec);
      _payload_bytes[spec] = samples * item_size + timestamp_share;
    }
  }
  updateLoadButton();
  registerAllSeries();
  setStatus(QString("Flight %1: %2 topics in the curve list. Expand one or drop a series on a "
                    "plot to fetch it, or download all.")
                .arg(_current_flight_id)
                .arg(datasets.size()));
  // A deep link ends here: the flight is open and every series is a drag
  // away. "Download all" is for pulling everything up front.
  _link_in_progress = false;
  fetchWinchLog();
  fetchDrsLog();
}

void FmsBrowserWidget::fetchWinchLog()
{
#ifdef FMS_WINCH_LOG
  // FMS aligns its CSV logs to the ULog with the UTC time of the first GNSS
  // fix; ask for the same series, in its order of preference
  QUrlQuery utc_query;
  utc_query.addQueryItem("layout", "pjs2");
  for (const char* spec : { "vehicle_gps_position_0.time_utc_usec", "sensor_gps_0.time_utc_usec",
                            "sensor_gps_1.time_utc_usec" })
  {
    if (_all_specs.contains(spec))
    {
      utc_query.addQueryItem("field", spec);
    }
  }
  if (!utc_query.hasQueryItem("field"))
  {
    return;  // no way to place the winch log on the ULog's time axis
  }

  const int flight_id = _current_flight_id;
  QNetworkReply* reply = apiGet(QString("/api/flight/%1/").arg(flight_id));
  connect(reply, &QNetworkReply::finished, this, [this, reply, flight_id, utc_query]() {
    reply->deleteLater();
    const QJsonObject flight = QJsonDocument::fromJson(reply->readAll()).object();
    if (flight_id != _current_flight_id || reply->error() != QNetworkReply::NoError ||
        flight["winch_log"].isNull() || flight["winch_log"].isUndefined())
    {
      return;
    }
    QNetworkReply* zip_reply =
        apiGet(QString("/api/flight/download_logs/?id=%1&log_types=winch_log").arg(flight_id));
    connect(zip_reply, &QNetworkReply::finished, this, [this, zip_reply, flight_id, utc_query]() {
      zip_reply->deleteLater();
      if (flight_id != _current_flight_id)
      {
        return;
      }
      if (zip_reply->error() != QNetworkReply::NoError)
      {
        setStatus("Winch log download error: " + zip_reply->errorString(), true);
        return;
      }
      const QByteArray zip = zip_reply->readAll();
      QNetworkReply* utc_reply = apiGet(QString("/api/analysis/flights/%1/ulog-series/?%2")
                                            .arg(flight_id)
                                            .arg(utc_query.toString(QUrl::FullyEncoded)));
      connect(utc_reply, &QNetworkReply::finished, this, [this, utc_reply, flight_id, zip]() {
        utc_reply->deleteLater();
        if (flight_id != _current_flight_id)
        {
          return;
        }
        if (utc_reply->error() != QNetworkReply::NoError)
        {
          setStatus("Winch log: cannot read the GNSS time: " + utc_reply->errorString(), true);
          return;
        }
        importWinchLog(flight_id, zip, utc_reply->readAll());
      });
    });
  });
#endif
}

void FmsBrowserWidget::fetchDrsLog()
{
  const int flight_id = _current_flight_id;
  // A DRS log runs to 100 MB. FMS hands out a link to it on S3 instead of
  // sending it: FMS ends a response after 60 s, too soon on a slow connection.
  QNetworkReply* url_reply =
      apiGet(QString("/api/flight/%1/log-url/?log_type=drs_log").arg(flight_id));
  connect(url_reply, &QNetworkReply::finished, this, [this, url_reply, flight_id]() {
    url_reply->deleteLater();
    if (flight_id != _current_flight_id)
    {
      return;
    }
    if (url_reply->error() == QNetworkReply::ContentNotFoundError)
    {
      return;  // the flight has no DRS log
    }
    const QUrl url(QJsonDocument::fromJson(url_reply->readAll()).object()["url"].toString());
    if (url_reply->error() != QNetworkReply::NoError || url.isEmpty())
    {
      setStatus("DRS log: FMS gave no link to it: " + url_reply->errorString(), true);
      return;
    }
    // Not apiGet: the link is presigned, and S3 refuses a second credential
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply* reply = _network->get(request);
    const QString downloading =
        QString("Flight %1: downloading the DRS parachute log").arg(flight_id);
    setStatus(downloading + "...");
    connect(reply, &QNetworkReply::downloadProgress, this,
            [this, reply, flight_id, downloading](qint64 received, qint64 total) {
              if (flight_id != _current_flight_id)
              {
                reply->abort();  // another flight is open: free the link for its data
                return;
              }
              // the status line is shared: leave it once another load has said something
              if (_status_label->text().startsWith(downloading))
              {
                setStatus(QString("%1, %2%3 MB...")
                              .arg(downloading)
                              .arg(received / 1e6, 0, 'f', 0)
                              .arg(total > 0 ? QString(" of %1").arg(total / 1e6, 0, 'f', 0) :
                                               QString()));
              }
            });
    connect(reply, &QNetworkReply::finished, this, [this, reply, flight_id]() {
      reply->deleteLater();
      if (flight_id != _current_flight_id)
      {
        return;
      }
      if (reply->error() != QNetworkReply::NoError)
      {
        setStatus("DRS log download error: " + reply->errorString(), true);
        return;
      }
      const QByteArray log = reply->readAll();
      const std::string_view data(log.constData(), size_t(log.size()));
      // The DRS clock starts at its own boot; the flight controller's SYSTEM_TIME
      // messages it logged put it on PX4 boot time, the ULog's time axis.
      const auto offset = drs::px4BootOffset(data);
      PJ::PlotDataMapRef map;
      if (!drs::loadSeries(data, (seriesPrefix() + "aviant_drs/").toStdString(),
                           offset.value_or(0.0), map))
      {
        setStatus("DRS log: not a DRS parachute log of firmware v2.9 or later", true);
        return;
      }
      emitImport(map);
      if (offset)
      {
        setStatus(QString("Flight %1: added the DRS parachute log (aviant_drs)").arg(flight_id));
      }
      else
      {
        setStatus(
            QString("Flight %1: added the DRS parachute log (aviant_drs), but on the DRS "
                    "clock: it has no SYSTEM_TIME from the flight controller to align it with "
                    "the ULog")
                .arg(flight_id),
            true);
      }
    });
  });
}

void FmsBrowserWidget::importWinchLog(int flight_id, const QByteArray& zip,
                                      const QByteArray& utc_payload)
{
#ifdef FMS_WINCH_LOG
  // UTC at boot from the first sample with a fix, of the first series that has one
  std::map<QString, double> utc_at_boot;
  QJsonObject header;
  parseSeriesPayload(utc_payload, &header,
                     [&](const QString&, int, const QString&, const QString& spec,
                         const double* timestamps, const double* values, int count) {
                       for (int i = 0; i < count; i++)
                       {
                         if (values[i] > 0 && values[i] * 1e-6 > timestamps[i])
                         {
                           utc_at_boot[spec] = values[i] * 1e-6 - timestamps[i];
                           break;
                         }
                       }
                     });
  double utc_at_boot_s = 0;
  for (const char* spec : { "vehicle_gps_position_0.time_utc_usec", "sensor_gps_0.time_utc_usec",
                            "sensor_gps_1.time_utc_usec" })
  {
    if (utc_at_boot.count(spec))
    {
      utc_at_boot_s = utc_at_boot[spec];
      break;
    }
  }
  if (utc_at_boot_s <= 0)
  {
    setStatus("Winch log: the flight log has no GNSS time to align it with", true);
    return;
  }

  QString error;
  const QByteArray csv = fms::unzipFirstFile(zip, &error);
  if (csv.isEmpty())
  {
    setStatus("Winch log: " + error, true);
    return;
  }
  PJ::PlotDataMapRef map;
  const QString topic = seriesPrefix() + topicLabel("aviant_winch", 0);
  auto group = map.getOrCreateGroup(topic.toStdString());
  size_t samples = 0;
  for (const auto& [field, points] : fms::parseWinchLog(csv, utc_at_boot_s))
  {
    auto plot_it = map.addNumeric((topic + "/" + field).toStdString(), group);
    for (const auto& [t, value] : points)
    {
      plot_it->second.pushBack(PJ::PlotData::Point(t, value));
    }
    samples += points.size();
  }
  if (samples == 0)
  {
    setStatus("Winch log: no samples during the flight log", true);
    return;
  }
  emitImport(map);
  setStatus(QString("Flight %1: added the winch log (aviant_winch, %2 series)")
                .arg(flight_id)
                .arg(map.numeric.size()));
#else
  Q_UNUSED(flight_id);
  Q_UNUSED(zip);
  Q_UNUSED(utc_payload);
#endif
}

void FmsBrowserWidget::registerAllSeries()
{
  // Every series of the flight goes into the curve list now, empty. The host
  // asks for the data (fetchSeries) the moment one is placed on a plot, so a
  // 49-minute flight opens in the time ulog-info takes instead of the time
  // its gigabytes take. Parameters are one point each and come along now.
  PJ::PlotDataMapRef map;
  const QString prefix = seriesPrefix();
  for (const auto& [name, spec] : _spec_by_series)
  {
    const QString topic = name.mid(prefix.size(), name.lastIndexOf('/') - prefix.size());
    auto group = map.getOrCreateGroup((prefix + topic).toStdString());
    map.addNumeric(name.toStdString(), group);
  }
  if (_parameters_check->isChecked() && !_parameters_imported)
  {
    importParameters(map);
    _parameters_imported = true;
  }
  emitImport(map);
}

QString FmsBrowserWidget::seriesName(const QString& dataset, int multi_id,
                                     const QString& field) const
{
  return seriesPrefix() + topicLabel(dataset, multi_id) + "/" + fieldLabel(field);
}

void FmsBrowserWidget::fetchSeries(const QString& series_name)
{
  const auto spec_it = _spec_by_series.find(series_name);
  if (spec_it == _spec_by_series.end())
  {
    return;  // not one of ours
  }
  // Fetch the whole topic, not just the field: the timestamps are shared
  // anyway, the siblings are usually next, and one request beats a dozen.
  const QString topic = series_name.mid(0, series_name.lastIndexOf('/')).mid(seriesPrefix().size());
  QStringList specs;
  for (const QString& spec : _specs_by_topic[topic])
  {
    if (!_loaded_specs.count(spec) && !_requested_specs.count(spec))
    {
      specs.append(spec);
    }
  }
  if (specs.isEmpty())
  {
    return;  // loaded, or already on its way
  }
  enqueueSpecs(specs);
}

void FmsBrowserWidget::updateLoadButton()
{
  _download_all_button->setEnabled(!_all_specs.isEmpty() && !_loading);
  _cancel_button->setEnabled(_loading);
}

void FmsBrowserWidget::startDownload(const QStringList& specs, int already_loaded)
{
  if (specs.isEmpty())
  {
    setStatus(already_loaded ? "All selected series are already loaded." : "Nothing selected.");
    return;
  }
  enqueueSpecs(specs);
}

void FmsBrowserWidget::enqueueSpecs(const QStringList& specs)
{
  if (_loading)
  {
    // A download is running: join it. The pump picks the new specs up as
    // connections free, and the bar's total grows to match.
    for (const QString& spec : specs)
    {
      _requested_specs.insert(spec);
      _progress_total += progressWeight(spec);
    }
    _pending_specs.append(specs);
    updateProgress();
    reportTopicProgress();
    pumpRequests();
    return;
  }
  _pending_specs = specs;
  _loading = true;
  _progress_total = 0;
  _progress_done = 0;
  for (const QString& spec : specs)
  {
    _requested_specs.insert(spec);
    _progress_total += progressWeight(spec);
  }
  _progress_bar->setValue(0);
  _progress_bar->show();
  _downloaded_bytes = 0;
  _wire_bytes = 0;
  _downloaded_series = 0;
  _downloaded_samples = 0;
  _wait_ms = 0;
  _parse_ms = 0;
  _import_ms = 0;
  _download_timer.start();
  _progress_report_timer.start();
  qDebug() << "[ToolboxFMS] download start: flight" << _current_flight_id << "series"
           << specs.size() << "concurrency" << MAX_CONCURRENT_REQUESTS;
  updateLoadButton();
  reportTopicProgress();
  pumpRequests();
}

void FmsBrowserWidget::downloadAll()
{
  QStringList specs;
  int skipped = 0;
  for (const QString& spec : _all_specs)
  {
    if (_loaded_specs.count(spec))
    {
      skipped++;
    }
    else
    {
      specs.append(spec);
    }
  }
  if (specs.isEmpty())
  {
    setStatus(skipped ? "All series of this flight are already loaded." : "Nothing to download.");
    _link_in_progress = false;
    return;
  }
  // The whole flight is what was asked for, so there is nothing left to do in
  // the panel: go back to the plots and let the progress dialog take over.
  // The host hides this widget synchronously on closed(), which is what makes
  // startDownload() put up the dialog.
  emit closed();
  startDownload(specs, skipped);
}

void FmsBrowserWidget::pumpRequests()
{
  while (_in_flight < MAX_CONCURRENT_REQUESTS && !_pending_specs.isEmpty())
  {
    requestNextBatch();
  }
  if (_in_flight == 0)
  {
    _loading = false;
    _link_in_progress = false;
    _requested_specs.clear();
    reportTopicProgress();
    finishProgress();
    const qint64 total_ms = qMax<qint64>(_download_timer.elapsed(), 1);
    qDebug().nospace() << "[ToolboxFMS] download done: " << _downloaded_series << " series, "
                       << _downloaded_samples << " samples, " << _downloaded_bytes / 1024 / 1024
                       << " MiB (" << _wire_bytes / 1024 / 1024 << " MiB on the wire) in "
                       << total_ms << " ms (" << (_wire_bytes / 1024 * 1000 / total_ms)
                       << " KiB/s) - summed across connections: waiting " << _wait_ms
                       << " ms, parsing " << _parse_ms << " ms, importing " << _import_ms << " ms";
    updateLoadButton();
  }
}

qint64 FmsBrowserWidget::estimatedBytes(const QString& spec) const
{
  // A spec is '<dataset>_<multi_id>.<field>', and dataset names have no dot,
  // so the key is everything before the first one.
  // 0 when the server is older than the sample_count field, which just falls
  // back to batching by field count.
  const auto it = _sample_counts.find(spec.left(spec.indexOf('.')));
  return it == _sample_counts.end() ? 0 : it->second * BYTES_PER_SAMPLE;
}

qint64 FmsBrowserWidget::progressWeight(const QString& spec) const
{
  // At least one unit per series, so an old server without sample counts
  // still moves the bar - by series instead of by bytes.
  return std::max<qint64>(estimatedBytes(spec), 1);
}

void FmsBrowserWidget::requestNextBatch()
{
  QUrlQuery query;
  // Shared timestamps and native dtypes; an older server ignores this and
  // answers PJS1, which importSeriesPayload() still takes. Not "format":
  // Django REST Framework owns that parameter and 404s on unknown values.
  query.addQueryItem("layout", "pjs2");
  const int max_batch = std::min<int>(_pending_specs.size(), FIELDS_PER_REQUEST);
  int batch_size = 0;
  qint64 batch_bytes = 0;
  qint64 batch_weight = 0;
  while (batch_size < max_batch)
  {
    const qint64 spec_bytes = estimatedBytes(_pending_specs[batch_size]);
    QUrlQuery candidate = query;
    candidate.addQueryItem("field", _pending_specs[batch_size]);
    // always send at least one spec, however long or large it is
    if (batch_size > 0 && (candidate.toString(QUrl::FullyEncoded).size() > MAX_QUERY_CHARS ||
                           batch_bytes + spec_bytes > MAX_BATCH_BYTES))
    {
      break;
    }
    query = candidate;
    batch_bytes += spec_bytes;
    batch_weight += progressWeight(_pending_specs[batch_size]);
    batch_size++;
  }
  const QStringList batch = _pending_specs.mid(0, batch_size);
  _pending_specs.erase(_pending_specs.begin(), _pending_specs.begin() + batch_size);

  setStatus(QString("Downloading %1 series (%2 remaining)...")
                .arg(batch_size)
                .arg(_pending_specs.size()));

  // Relative to the download timer, so each in-flight batch can be timed
  // without a timer per request.
  const qint64 request_started_ms = _download_timer.elapsed();
  _in_flight++;
  QNetworkReply* reply = apiGet(QString("/api/analysis/flights/%1/ulog-series/?%2")
                                    .arg(_current_flight_id)
                                    .arg(query.toString(QUrl::FullyEncoded)));
  qint64 expected_bytes = 0;
  for (const QString& spec : batch)
  {
    const auto it = _payload_bytes.find(spec);
    expected_bytes += it == _payload_bytes.end() ? 0 : it->second;
  }
  _in_flight_batches[reply] = { batch, expected_bytes, 0.0 };
  connect(reply, &QNetworkReply::downloadProgress, this,
          [this, reply](qint64 received, qint64 total) {
            // Qt drops Content-Length once it decompresses, so the total is
            // usually -1 here and the bytes are the decompressed ones. Then
            // measure against what the batch should decompress to, which we
            // know from ulog-info's sample counts and types.
            auto& in_flight = _in_flight_batches[reply];
            const qint64 expected = total > 0 ? total : in_flight.expected_bytes;
            if (expected > 0)
            {
              in_flight.fraction = std::min(0.99, double(received) / double(expected));
            }
            // Many small steps per second across eight connections: redraw
            // the rows at most ten times a second.
            if (_progress_report_timer.elapsed() > 100)
            {
              _progress_report_timer.restart();
              updateProgress();
              reportTopicProgress();
            }
          });
  connect(reply, &QNetworkReply::finished, this,
          [this, reply, request_started_ms, batch_weight]() {
    reply->deleteLater();
    _in_flight_batches.erase(reply);
    const qint64 waited_ms = _download_timer.elapsed() - request_started_ms;
    _in_flight--;
    _progress_done += batch_weight;
    if (reply->error() != QNetworkReply::NoError)
    {
      setStatus("Series download error: " + reply->errorString() + " " +
                    QString::fromUtf8(reply->readAll().left(200)),
                true);
      // Stop sending more, but let the batches already in flight land: their
      // data is fine, and they have been paid for already.
      for (const QString& spec : _pending_specs)
      {
        _requested_specs.erase(spec);
      }
      _pending_specs.clear();
      updateProgress();
      reportTopicProgress();
      pumpRequests();
      return;
    }
    _wait_ms += waited_ms;
    const QByteArray payload = reply->readAll();
    // Qt hands back decompressed bytes, so take the wire size from the header
    // the server sent. Qt may drop Content-Length once it decodes, and the two
    // are equal when the response was not compressed at all, so only believe
    // it when it is actually smaller - otherwise report the payload and say so.
    const qint64 header_bytes = reply->rawHeader("Content-Length").toLongLong();
    const bool wire_known = header_bytes > 0 && header_bytes < payload.size();
    const qint64 sent = wire_known ? header_bytes : payload.size();
    _wire_bytes += sent;
    qDebug().nospace().noquote() << "[ToolboxFMS] batch: " << payload.size() / 1024 << " KiB ("
                       << (wire_known ? QString("%1 KiB on the wire, %2%")
                                            .arg(sent / 1024)
                                            .arg(payload.size() > 0 ? sent * 100 / payload.size() : 100)
                                      : QString("wire size unknown"))
                       << ") in " << waited_ms << " ms ("
                       << (waited_ms > 0 ? sent / 1024 * 1000 / waited_ms : 0) << " KiB/s )";
    importSeriesPayload(payload);
    updateProgress();
    reportTopicProgress();
    pumpRequests();
  });
}

void FmsBrowserWidget::addSeries(PJ::PlotDataMapRef& map, const QString& dataset, int multi_id,
                                 const QString& field, const double* timestamps,
                                 const double* values, int count)
{
  const QString name = seriesName(dataset, multi_id, field);
  auto group = map.getOrCreateGroup((seriesPrefix() + topicLabel(dataset, multi_id)).toStdString());
  auto plot_it = map.addNumeric(name.toStdString(), group);
  for (int i = 0; i < count; i++)
  {
    plot_it->second.pushBack(PJ::PlotData::Point(timestamps[i], values[i]));
  }
  _downloaded_samples += count;
}

bool FmsBrowserWidget::parseSeriesPayload(const QByteArray& payload, QJsonObject* header_out,
                                          const SeriesCallback& on_series)
{
  const bool pjs2 = payload.startsWith("PJS2");
  if (payload.size() < 8 || !(pjs2 || payload.startsWith("PJS1")))
  {
    setStatus("Unexpected series response format", true);
    return false;
  }
  quint32 header_len = 0;
  std::memcpy(&header_len, payload.constData() + 4, 4);
  if (payload.size() < 8 + qint64(header_len))
  {
    setStatus("Truncated series response", true);
    return false;
  }
  const QJsonObject header =
      QJsonDocument::fromJson(payload.mid(8, int(header_len))).object();
  *header_out = header;
  qint64 offset = 8 + header_len;
  auto remaining = [&](qint64 needed) {
    if (payload.size() < offset + needed)
    {
      setStatus("Truncated series response", true);
      return false;
    }
    return true;
  };

  if (pjs2)
  {
    // Per dataset: int64 microsecond deltas (first absolute), then each field
    // in its own dtype. See ULogSeriesView in flight-management.
    std::vector<qint64> deltas;
    std::vector<double> timestamps;
    std::vector<double> values;
    for (const QJsonValue& value : header["datasets"].toArray())
    {
      const QJsonObject dataset = value.toObject();
      const int count = dataset["count"].toInt();
      if (!remaining(qint64(count) * 8))
      {
        return false;
      }
      deltas.resize(size_t(count));
      std::memcpy(deltas.data(), payload.constData() + offset, size_t(count) * 8);
      offset += qint64(count) * 8;
      timestamps.resize(size_t(count));
      qint64 t_us = 0;
      for (int i = 0; i < count; i++)
      {
        t_us += deltas[size_t(i)];
        timestamps[size_t(i)] = double(t_us) / 1e6;
      }
      for (const QJsonValue& field_value : dataset["fields"].toArray())
      {
        const QJsonObject field = field_value.toObject();
        const QString dtype = field["dtype"].toString();
        const qint64 bytes = qint64(count) * dtypeSize(dtype);
        if (!remaining(bytes))
        {
          return false;
        }
        if (!widenValues(payload.constData() + offset, dtype, count, values))
        {
          setStatus("Unsupported series dtype " + dtype, true);
          return false;
        }
        offset += bytes;
        on_series(dataset["dataset"].toString(), dataset["multi_id"].toInt(),
                  field["field"].toString(), field["spec"].toString(), timestamps.data(),
                  values.data(), count);
      }
    }
  }
  else
  {
    // Per series: float64 seconds, then float64 values.
    std::vector<double> data;
    for (const QJsonValue& value : header["series"].toArray())
    {
      const QJsonObject series = value.toObject();
      const int count = series["count"].toInt();
      if (!remaining(qint64(count) * 16))
      {
        return false;
      }
      data.resize(size_t(count) * 2);
      std::memcpy(data.data(), payload.constData() + offset, size_t(count) * 16);
      offset += qint64(count) * 16;
      on_series(series["dataset"].toString(), series["multi_id"].toInt(),
                series["field"].toString(), series["spec"].toString(), data.data(),
                data.data() + count, count);
    }
  }

  return true;
}

void FmsBrowserWidget::importSeriesPayload(const QByteArray& payload)
{
  QElapsedTimer parse_timer;
  parse_timer.start();
  PJ::PlotDataMapRef map;
  int imported = 0;
  QJsonObject header;
  const bool parsed = parseSeriesPayload(
      payload, &header,
      [&](const QString& dataset, int multi_id, const QString& field, const QString& spec,
          const double* timestamps, const double* values, int count) {
        addSeries(map, dataset, multi_id, field, timestamps, values, count);
        _loaded_specs.insert(spec);
        _requested_specs.erase(spec);
        imported++;
      });
  if (!parsed)
  {
    return;
  }

  if (_parameters_check->isChecked() && !_parameters_imported)
  {
    importParameters(map);
    _parameters_imported = true;
  }
  _parse_ms += parse_timer.elapsed();
  _downloaded_bytes += payload.size();
  _downloaded_series += imported;

  QElapsedTimer import_timer;
  import_timer.start();
  emitImport(map);
  _import_ms += import_timer.elapsed();
  qDebug() << "[ToolboxFMS]  " << imported << "series parsed in" << parse_timer.elapsed()
           << "ms, imported in" << import_timer.elapsed() << "ms";

  QString message =
      QString("Imported %1 series from flight %2").arg(imported).arg(_current_flight_id);
  const QJsonArray missing = header["missing"].toArray();
  if (!missing.isEmpty())
  {
    message += QString(" (%1 unavailable)").arg(missing.size());
  }
  setStatus(message);
}

void FmsBrowserWidget::importParameters(PJ::PlotDataMapRef& map)
{
  const QString prefix = seriesPrefix();
  for (const auto& [name, value] : _parameters)
  {
    auto plot_it = map.addNumeric((prefix + "_parameters/" + name).toStdString());
    plot_it->second.pushBack(PJ::PlotData::Point(_log_start_time_s, value));
  }
}

void FmsBrowserWidget::emitImport(PJ::PlotDataMapRef& map)
{
  bool remove_old = false;
  if (_last_imported_flight_id != -1 && _last_imported_flight_id != _current_flight_id &&
      !_prefix_check->isChecked())
  {
    const auto answer = QMessageBox::question(
        this, "FMS Flight Browser",
        QString("Data from flight %1 is already loaded and the series names will collide.\n"
                "Clear the existing data?")
            .arg(_last_imported_flight_id),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
    remove_old = (answer == QMessageBox::Yes);
  }
  emit importData(map, remove_old);
  _last_imported_flight_id = _current_flight_id;
}

QString FmsBrowserWidget::topicLabel(const QString& dataset, int multi_id) const
{
  auto it = _instance_count.find(dataset);
  const bool multi = (it != _instance_count.end() && it->second > 1);
  if (!multi)
  {
    return dataset;
  }
  // same suffix convention as the ULog file loader: "topic.00", "topic.01", ...
  return dataset + QString(".%1").arg(multi_id, 2, 10, QChar('0'));
}

QString FmsBrowserWidget::fieldLabel(const QString& field)
{
  // convert array indices to the ULog file loader convention: "q[0]" -> "q.00"
  QString out = field;
  const QRegularExpression re("\\[(\\d+)\\]");
  int from = 0;
  QRegularExpressionMatch match;
  while ((match = re.match(out, from)).hasMatch())
  {
    const QString replacement =
        QString(".%1").arg(match.captured(1).toInt(), 2, 10, QChar('0'));
    out.replace(match.capturedStart(), match.capturedLength(), replacement);
    from = match.capturedStart() + replacement.size();
  }
  return out;
}

QString FmsBrowserWidget::seriesPrefix() const
{
  return _prefix_check->isChecked() ? QString("fms_%1/").arg(_current_flight_id) : QString();
}

void FmsBrowserWidget::cancelDownload()
{
  if (!_loading)
  {
    return;
  }
  // Batches already in flight still land and import: their data is fine.
  const int dropped = _pending_specs.size();
  for (const QString& spec : _pending_specs)
  {
    _requested_specs.erase(spec);
  }
  _pending_specs.clear();
  _link_in_progress = false;
  reportTopicProgress();
  setStatus(QString("Cancelled, %1 series not downloaded. Waiting for %2 batch(es) in flight...")
                .arg(dropped)
                .arg(_in_flight));
  pumpRequests();
}

std::map<QString, double> FmsBrowserWidget::inFlightFractions() const
{
  std::map<QString, double> fractions;
  for (const auto& [reply, batch] : _in_flight_batches)
  {
    for (const QString& spec : batch.specs)
    {
      fractions[spec] = batch.fraction;
    }
  }
  return fractions;
}

void FmsBrowserWidget::updateProgress()
{
  // Credit the batches on the wire with the share that has arrived.
  double in_flight_done = 0.0;
  for (const auto& [reply, batch] : _in_flight_batches)
  {
    for (const QString& spec : batch.specs)
    {
      in_flight_done += batch.fraction * double(progressWeight(spec));
    }
  }
  const int steps =
      _progress_total > 0 ?
          static_cast<int>((double(_progress_done) + in_flight_done) * PROGRESS_STEPS /
                           double(_progress_total)) :
          PROGRESS_STEPS;
  _progress_bar->setValue(std::min(steps, PROGRESS_STEPS));
}

void FmsBrowserWidget::reportTopicProgress()
{
  // Per topic: loaded weight against loaded plus still-requested weight, so
  // the row in the curve list counts up as its batches land. Only changes
  // are sent, and a topic with nothing requested is reported once as done.
  const QString prefix = seriesPrefix();
  const std::map<QString, double> fractions = inFlightFractions();
  for (const auto& [topic, specs] : _specs_by_topic)
  {
    double loaded = 0;
    double requested = 0;
    for (const QString& spec : specs)
    {
      const double weight = double(progressWeight(spec));
      if (_requested_specs.count(spec))
      {
        // partly here already if its batch is on the wire
        const auto f = fractions.find(spec);
        const double fraction = f == fractions.end() ? 0.0 : f->second;
        loaded += fraction * weight;
        requested += (1.0 - fraction) * weight;
      }
      else if (_loaded_specs.count(spec))
      {
        loaded += weight;
      }
    }
    // 100 is reserved for "nothing requested": a topic whose last bytes are
    // arriving shows 99 until its batch is imported.
    const int percent = requested == 0 ? 100 :
                        std::min(99, static_cast<int>(loaded * 100.0 / (loaded + requested)));
    const auto reported = _reported_percent.find(topic);
    const int previous = reported == _reported_percent.end() ? 100 : reported->second;
    if (percent != previous)
    {
      _reported_percent[topic] = percent;
      emit groupProgress(prefix + topic, percent);
    }
  }
}

void FmsBrowserWidget::finishProgress()
{
  _progress_bar->hide();
}

void FmsBrowserWidget::setStatus(const QString& text, bool error)
{
  _status_label->setStyleSheet(error ? "color: red" : "");
  _status_label->setText(text);
  if (error && _link_in_progress)
  {
    // The user clicked a link and is looking at an empty plot view: a red
    // label in a hidden panel would go unseen, so bring the panel up.
    _link_in_progress = false;
    emit showRequested();
  }
}
