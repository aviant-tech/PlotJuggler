#include "drs_log.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <set>

namespace drs
{
namespace
{
// Record types.
enum : uint8_t
{
  IMU = 0x01,
  BARO = 0x02,
  PWM1 = 0x03,
  PWM2 = 0x04,
  GNSS = 0x05,
  TEMPERATURE = 0x06,
  TEXT = 0x07,
  PARAMETER = 0x08,
  DEPLOY_INDICATORS = 0x09,
  STATE = 0x0A,
  ERROR = 0x0B,
  POWER = 0x0C,
  SYS_INFO = 0x0D,
  MAVLINK = 0x0F,
  SBUS = 0x10,
  EXT_ATTITUDE = 0x12,
  EXT_VELOCITY = 0x13,
  IMU_SINGLE = 0x14,
  SENSOR_FUSION = 0x15,
  GNSS_RF_INFO = 0x16,
  MARKER = 0xB0,
};

// Payload length of the types whose length is fixed, 0 for the others.
size_t fixedLength(uint8_t kind)
{
  switch (kind)
  {
    case IMU:
      return 109;
    case BARO:
    case SENSOR_FUSION:
      return 45;
    case PWM1:
    case PWM2:
    case TEMPERATURE:
    case POWER:
      return 8;
    case GNSS:
      return 49;
    case PARAMETER:
    case DEPLOY_INDICATORS:
    case STATE:
      return 12;
    case ERROR:
      return 20;
    case SBUS:
      return 22;
    case EXT_ATTITUDE:
      return 16;
    case EXT_VELOCITY:
      return 17;
    case IMU_SINGLE:
      return 68;
    case GNSS_RF_INFO:
      return 6;
    default:
      return 0;
  }
}

// Mavlink payload length and name by event number (payload byte 4).
constexpr size_t MAVLINK_LENGTHS[] = { 17, 21, 23, 26, 8, 31, 29, 12, 12, 12, 12, 12, 14, 36, 18 };
constexpr const char* MAVLINK_EVENTS[] = {
  "HEARTBEAT",          "SYSTEM_TIME",         "PING",      "PARAM_REQUEST_READ",
  "PARAM_REQUEST_LIST", "PARAM_VALUE",         "PARAM_SET", "CMD_DO_PARACHUTE",
  "CMD_REBOOT",         "CMD_REQUEST_MESSAGE", "FTP",       "AUTOPILOT_VERSION",
  "MESSAGE_INTERVAL",   "CMD_USER_1",          "ACK",
};
constexpr uint8_t MAVLINK_EVENT_COUNT = std::size(MAVLINK_LENGTHS);
constexpr uint8_t SYSTEM_TIME_EVENT = 1;

constexpr const char* PARAMETER_NAMES[] = {
  "TAKEOFF_HEIGHT",   "MAX_BANK_ANGLE",    "MAX_SINKRATE",        "MAX_YAWRATE",
  "MIN_ACCELERATION", "POWER_MONITOR",     "MANUAL_DEPLOY_INPUT", "INTERFACE",
  "UART_BAUDRATE",    "GNSS_MODE",         "GNSS_TIMEOUT_DEPLOY", "DEPLOY_DELAY",
  "LOG_MODE",         "INST_ANGLE_ROLL",   "INST_ANGLE_PITCH",    "INST_ANGLE_YAW",
  "MAX_TEMP_CELSIUS", "PWM_MOTORS_ENABLE", "PWM_MOTORS_DISABLE",  "MAX_CAL_TIME",
  "CUSTOM_NUMBER",
};

// Raw parameter values are integers; a few are stored scaled.
double parameterScale(uint32_t id)
{
  switch (id)
  {
    case 0:
      return 0.1;
    case 2:
    case 4:
      return 0.01;
    case 8:
      return 100.0;
    case 11:
      return 0.001;
    default:
      return 1.0;
  }
}

constexpr const char* IMU_FIELDS[] = {
  "acc1_x",    "acc1_y",  "acc1_z",    "gyro1_x",   "gyro1_y", "gyro1_z",   "mag1_x",
  "mag1_y",    "mag1_z",  "acc1_norm", "acc2_x",    "acc2_y",  "acc2_z",    "gyro2_x",
  "gyro2_y",   "gyro2_z", "mag2_x",    "mag2_y",    "mag2_z",  "acc2_norm", "roll_rev",
  "pitch_rev", "yaw_rev", "roll_old",  "pitch_old", "yaw_old",
};
constexpr const char* BARO_FIELDS[] = {
  "altitude1", "altitude1_lpf", "pressure1", "temperature1", "vertical velocity1",
  "altitude2", "altitude2_lpf", "pressure2", "temperature2", "vertical velocity2",
};
constexpr const char* FUSION_FIELDS[] = {
  "roll",     "pitch",     "yaw",     "altitude",     "vertical velocity",
  "roll_GDC", "pitch_GDC", "yaw_GDC", "altitude_GDC", "vertical velocity_GDC",
};

template <typename T>
T read(const uint8_t* p, size_t offset)
{
  T value;
  std::memcpy(&value, p + offset, sizeof(T));  // the log is little-endian, like the targets
  return value;
}

// Latin-1 to UTF-8.
std::string fromLatin1(const uint8_t* begin, const uint8_t* end, bool inverted)
{
  std::string out;
  for (const uint8_t* c = begin; c != end; c++)
  {
    const uint8_t byte = inverted ? uint8_t(~*c) : *c;
    if (byte < 0x80)
    {
      out += char(byte);
    }
    else
    {
      out += char(0xC0 | (byte >> 6));
      out += char(0x80 | (byte & 0x3F));
    }
  }
  return out;
}

// Payload length of the record whose payload starts at start, or 0 when these
// bytes cannot be a record: unknown type, truncated, or a zero timestamp.
size_t payloadLength(uint8_t kind, const uint8_t* data, size_t size, size_t start)
{
  const size_t available = size - start;
  size_t length = 0;
  if (kind == TEXT)
  {
    // The text is NUL terminated.
    if (available > 4)
    {
      const void* end = std::memchr(data + start + 4, 0, available - 4);
      length = end ? size_t(static_cast<const uint8_t*>(end) - (data + start)) + 1 : 0;
    }
  }
  else if (kind == SYS_INFO)
  {
    length = available >= 27 ? 27 + 15 * size_t(data[start + 26]) : 0;
  }
  else if (kind == MAVLINK)
  {
    const uint8_t event = available >= 5 ? data[start + 4] : MAVLINK_EVENT_COUNT;
    length = event < MAVLINK_EVENT_COUNT ? MAVLINK_LENGTHS[event] : 0;
  }
  else
  {
    length = fixedLength(kind);
  }
  if (length == 0 || length > available || read<uint32_t>(data, start) == 0)
  {
    return 0;
  }
  return length;
}

// Builds the fields of one record, reusing the vector between records.
class Decoder
{
public:
  const char* decode(uint8_t kind, const uint8_t* p);
  const std::vector<Field>& fields() const
  {
    return _fields;
  }

private:
  void add(std::string_view name, double value)
  {
    Field& field = _fields.emplace_back();
    field.name = name;
    field.value = value;
  }
  void addText(std::string_view name, std::string text)
  {
    Field& field = _fields.emplace_back();
    field.name = name;
    field.text = std::move(text);
    field.is_text = true;
  }
  // Names built at run time live here, so Field can point to them.
  std::string_view intern(std::string name)
  {
    return *_names.insert(std::move(name)).first;
  }
  void mavlink(const uint8_t* p);

  std::vector<Field> _fields;
  std::set<std::string> _names;
};

const char* Decoder::decode(uint8_t kind, const uint8_t* p)
{
  _fields.clear();
  const auto bit = [](uint32_t flags, int k) { return double((flags >> k) & 1); };
  switch (kind)
  {
    case IMU: {
      for (size_t i = 0; i < std::size(IMU_FIELDS); i++)
      {
        add(IMU_FIELDS[i], read<float>(p, 5 + 4 * i));
      }
      add("imu1_valid", bit(p[4], 1));
      add("imu2_valid", bit(p[4], 2));
      add("calibrated", bit(p[4], 0));
      return "imu";
    }
    case BARO: {
      for (size_t i = 0; i < std::size(BARO_FIELDS); i++)
      {
        add(BARO_FIELDS[i], read<float>(p, 5 + 4 * i));
      }
      add("baro1_valid", bit(p[4], 0));
      add("baro2_valid", bit(p[4], 1));
      return "baro";
    }
    case PWM1:
      add("PWM1", read<uint32_t>(p, 4));
      return "pwm";
    case PWM2:
      add("PWM2", read<uint32_t>(p, 4));
      return "pwm";
    case GNSS:
      add("iTOW", read<uint32_t>(p, 4));
      add("valid", p[8]);
      add("fixtype", p[12]);
      add("numSV", p[16]);
      add("longitude [deg]", read<int32_t>(p, 20) * 1e-7);
      add("latitude [deg]", read<int32_t>(p, 24) * 1e-7);
      add("altitude [m]", read<int32_t>(p, 28) * 1e-3);
      add("hAcc [m]", read<int32_t>(p, 32) * 1e-3);
      add("vAcc [m]", read<int32_t>(p, 36) * 1e-3);
      add("pDOP", read<uint16_t>(p, 40) * 1e-3);
      add("horVel [m/s]", read<float>(p, 44));
      add("validity", p[48] & 3);
      return "gnss";
    case TEMPERATURE:
      add("temperature", read<float>(p, 4));
      return "temp";
    case TEXT:
      // Stored bitwise inverted, after the timestamp, NUL terminated.
      addText("text",
              fromLatin1(p + 4, p + 4 + std::strlen(reinterpret_cast<const char*>(p + 4)), true));
      return "text";
    case PARAMETER: {
      const uint32_t id = read<uint32_t>(p, 4);
      add("paramID", id);
      addText("name",
              id < std::size(PARAMETER_NAMES) ? PARAMETER_NAMES[id] : "param" + std::to_string(id));
      add("value", read<int32_t>(p, 8) * parameterScale(id));
      return "param";
    }
    case DEPLOY_INDICATORS: {
      const uint16_t flags = read<uint16_t>(p, 8);
      add("takeoff", bit(flags, 7));
      add("motion", bit(flags, 9));
      add("banking", bit(flags, 6));
      add("freefall", bit(flags, 5));
      add("gnss_lost", bit(flags, 4));
      add("gnss_jammed", bit(flags, 10));
      add("powerState", read<int8_t>(p, 6));
      add("outside_geofence", bit(flags, 3));
      add("sinkrate", bit(flags, 2));
      add("yawrate", bit(flags, 1));
      add("maxtemp", bit(flags, 8));
      add("pwm1", read<int8_t>(p, 4));
      add("pwm2", read<int8_t>(p, 5));
      add("deployTimer", bit(flags, 0));
      add("mavlinkAPI_commandMode", read<int8_t>(p, 10));
      add("sbus_deployMode", p[11]);
      return "deplInd";
    }
    case STATE:
      add("alarmlevel", read<uint32_t>(p, 8));
      add("DRS_state", read<uint32_t>(p, 4));
      return "state";
    case ERROR:
      add("code", read<uint32_t>(p, 4));
      add("errorflags2 (hex)", read<uint32_t>(p, 16));
      add("errorflags1 (hex)", read<uint32_t>(p, 12));
      add("errorflags0 (hex)", read<uint32_t>(p, 8));
      return "error";
    case POWER:
      add("power state", read<uint32_t>(p, 4));
      return "power";
    case SYS_INFO: {
      add("free heap current", read<uint32_t>(p, 4));
      add("free heap min. ever", read<uint32_t>(p, 8));
      add("free KiB on SD-card", read<uint32_t>(p, 12));
      add("maxBytesInLogBuf", read<uint16_t>(p, 16));
      add("maxBytesInInterfaceBuf", read<uint16_t>(p, 18));
      add("maxBytesInManDepBuf", read<uint16_t>(p, 20));
      add("maxBytesInGnssBuf", read<uint16_t>(p, 22));
      add("logQueueLength", read<uint16_t>(p, 24));
      // Then one 15-byte block per task.
      for (size_t task = 0; task < p[26]; task++)
      {
        const size_t o = 27 + 15 * task;
        const std::string prefix = "task" + std::to_string(p[o]) + "/";
        add(intern(prefix + "state"), p[o + 1]);
        add(intern(prefix + "prio"), p[o + 2]);
        add(intern(prefix + "stack high water mark"), read<uint32_t>(p, o + 3));
        add(intern(prefix + "CPU utilization current [%]"), read<float>(p, o + 7));
        add(intern(prefix + "CPU utilization total [%]"), read<float>(p, o + 11));
      }
      return "sysInfo";
    }
    case MAVLINK:
      mavlink(p);
      return "mavlink";
    case SBUS:
      for (size_t i = 0; i < 9; i++)
      {
        add(intern("CH" + std::to_string(i + 1)), read<uint16_t>(p, 4 + 2 * i));
      }
      return "sbus";
    case EXT_ATTITUDE:
      add("roll", read<float>(p, 4));
      add("pitch", read<float>(p, 8));
      add("yaw", read<float>(p, 12));
      return "extAttitude";
    case EXT_VELOCITY:
      add("vel_x", read<float>(p, 4));
      add("vel_y", read<float>(p, 8));
      add("vel_z", read<float>(p, 12));
      add("kind", p[16]);
      return "extVelocity";
    case IMU_SINGLE:
      for (size_t i = 0; i < 16; i++)
      {
        add(intern("f" + std::to_string(i)), read<float>(p, 4 + 4 * i));
      }
      return "imuSingle";
    case SENSOR_FUSION:
      // Flag bit 0 validates the attitude values, bit 1 the altitude ones; the
      // vendor leaves invalid cells empty, so invalid values are dropped.
      for (size_t i = 0; i < std::size(FUSION_FIELDS); i++)
      {
        if (p[4] & (i % 5 >= 3 ? 2 : 1))
        {
          add(FUSION_FIELDS[i], read<float>(p, 5 + 4 * i));
        }
      }
      return "sensorFusion";
    case GNSS_RF_INFO:
      add("jammingState", p[4]);
      add("cwSuppression", p[5]);
      return "gnssInfo";
    default:
      return nullptr;
  }
}

void Decoder::mavlink(const uint8_t* p)
{
  const uint8_t event = p[4];
  const std::string name = MAVLINK_EVENTS[event];
  add("sequence", p[5]);
  add("sender sysID", p[6]);
  add("sender compID", p[7]);
  add("event", event);
  addText("MAVLink event", name);
  // Event-specific fields start at byte 8. Events share field names ("type",
  // "target_system"), so they are named "<event>/<field>".
  const uint8_t* q = p + 8;
  const auto field = [&](const char* field_name, double value) {
    add(intern(name + "/" + field_name), value);
  };
  const auto param_id = [&]() {
    const uint8_t* end = static_cast<const uint8_t*>(std::memchr(q, 0, 16));
    addText(intern(name + "/id"), fromLatin1(q, end ? end : q + 16, false));
  };
  switch (event)
  {
    case 0:  // HEARTBEAT
      field("type", q[0]);
      field("autopilot", q[1]);
      field("base_mode", q[2]);
      field("custom_mode", read<uint32_t>(q, 3));
      field("system_status", q[7]);
      field("mavlink_version", q[8]);
      break;
    case SYSTEM_TIME_EVENT:
      field("time_unix_usec", double(read<uint64_t>(q, 0)));
      field("time_boot_ms", read<uint32_t>(q, 8));
      break;
    case 2:  // PING
      field("time_usec", double(read<uint64_t>(q, 0)));
      field("seq", read<uint32_t>(q, 8));
      field("target_system", q[12]);
      field("target_component", q[13]);
      break;
    case 3:  // PARAM_REQUEST_READ
      param_id();
      field("index", read<uint16_t>(q, 16));
      break;
    case 5:  // PARAM_VALUE
    case 6:  // PARAM_SET
      param_id();
      field("value", read<float>(q, 16));
      field("type", q[20]);
      if (event == 5)
      {
        field("count", q[21]);
        field("index", q[22]);
      }
      break;
    case 7:  // CMD_DO_PARACHUTE
      field("parachute_action", read<int32_t>(q, 0));
      break;
    case 11:  // AUTOPILOT_VERSION
      field("vendor_id", read<uint16_t>(q, 0));
      field("product_id", read<uint16_t>(q, 2));
      break;
    case 12:  // MESSAGE_INTERVAL
      field("interval_us", read<int32_t>(q, 0));
      field("message_id", read<uint16_t>(q, 4));
      break;
    case 13:  // CMD_USER_1
      for (int i = 0; i < 7; i++)
      {
        add(intern(name + "/param" + std::to_string(i + 1)), read<float>(q, 4 * i));
      }
      break;
    case 14:  // ACK
      field("command", read<uint16_t>(q, 0));
      field("result", q[2]);
      field("progress", q[3]);
      field("result_param2", read<int32_t>(q, 4));
      field("target_system", q[8]);
      field("target_component", q[9]);
      break;
    default:
      break;
  }
}

// Length of the first line, newline included, when it is the firmware id of
// a log this decoder understands ("DRS_Parachute v2.9.0" or later), else 0.
// Firmware before v2.9 compressed the stream (LZ77), which is not handled.
size_t headerLength(std::string_view data)
{
  const size_t newline = data.find('\n');
  if (newline == std::string_view::npos || newline > 64)
  {
    return 0;
  }
  const std::string line(data.substr(0, newline));
  int major = 0, minor = 0, patch = 0, end = 0;
  if (std::sscanf(line.c_str(), "DRS_Parachute v%d.%d.%d%n", &major, &minor, &patch, &end) != 3 ||
      size_t(end) != line.size() || major < 2 || (major == 2 && minor < 9))
  {
    return 0;
  }
  return newline + 1;
}

double fieldValue(const std::vector<Field>& fields, std::string_view name, double fallback)
{
  for (const Field& field : fields)
  {
    if (field.name == name)
    {
      return field.value;
    }
  }
  return fallback;
}
}  // namespace

bool forEachRecord(std::string_view data_view, const RecordCallback& on_record)
{
  size_t pos = headerLength(data_view);
  if (pos == 0)
  {
    return false;
  }
  const auto* data = reinterpret_cast<const uint8_t*>(data_view.data());
  const size_t size = data_view.size();
  Decoder decoder;
  while (pos + 2 <= size)
  {
    const uint8_t kind = data[pos];
    const size_t start = pos + 2;
    // The marker is the one record without a timestamp: a single 0x0b byte.
    if (kind == MARKER)
    {
      pos += (start < size && data[start] == 0x0B) ? 3 : 1;
      continue;
    }
    const size_t length = payloadLength(kind, data, size, start);
    // Like the vendor parser: on anything that does not look like a record,
    // drop one byte and try again from the next one.
    if (length == 0)
    {
      pos++;
      continue;
    }
    const uint8_t* payload = data + start;
    if (const char* topic = decoder.decode(kind, payload))
    {
      on_record(read<uint32_t>(payload, 0) / 100000.0, topic, decoder.fields());
    }
    pos = start + length;
  }
  return true;
}

std::optional<double> px4BootOffset(std::string_view data)
{
  constexpr double FC_COMPID = 1;
  const std::string time_boot_ms = std::string(MAVLINK_EVENTS[SYSTEM_TIME_EVENT]) + "/time_boot_ms";
  std::vector<double> offsets;
  forEachRecord(data, [&](double time_s, const char* topic, const std::vector<Field>& fields) {
    if (std::strcmp(topic, "mavlink") != 0 ||
        fieldValue(fields, "event", -1) != SYSTEM_TIME_EVENT ||
        fieldValue(fields, "sender compID", -1) != FC_COMPID)
    {
      return;
    }
    offsets.push_back(fieldValue(fields, time_boot_ms, 0) * 1e-3 - time_s);
  });
  if (offsets.empty())
  {
    return std::nullopt;
  }
  std::nth_element(offsets.begin(), offsets.begin() + offsets.size() / 2, offsets.end());
  return offsets[offsets.size() / 2];
}
}  // namespace drs
