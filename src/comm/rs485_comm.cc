// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#include "rs485_comm.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// clang-format off: Windows SDK headers require windows.h first.
#include <windows.h>
#include <setupapi.h>
#include <winioctl.h>
// clang-format on
#if defined(__MINGW32__) && !defined(_PHYSICAL_ADDRESS)
typedef LARGE_INTEGER PHYSICAL_ADDRESS;
#endif
#include <ntddser.h>
#pragma comment(lib, "setupapi.lib")
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifdef GHAND_NO_LIBMODBUS
// Stub implementation when libmodbus is not available
struct modbus_t {};
inline modbus_t* modbus_new_rtu(const char*, int, char, int, int) {
  return nullptr;
}
inline void modbus_set_response_timeout(modbus_t*, uint32_t, uint32_t) {}
inline void modbus_set_slave(modbus_t*, int) {}
inline int modbus_connect(modbus_t*) { return -1; }
inline void modbus_close(modbus_t*) {}
inline void modbus_free(modbus_t*) {}
inline int modbus_read_registers(modbus_t*, int, int, uint16_t*) { return -1; }
inline int modbus_read_input_registers(modbus_t*, int, int, uint16_t*) {
  return -1;
}
inline int modbus_write_register(modbus_t*, int, uint16_t) { return -1; }
inline int modbus_write_registers(modbus_t*, int, int, const uint16_t*) {
  return -1;
}
#else
#include <modbus/modbus.h>
#endif

#include <map>

#include "callback_guard.h"
#include "ghand/logging.h"
#include "logging_macros.h"
#include "protocol_constants.h"
#include "register_codec.h"

namespace ghand {
namespace internal {

namespace {

// libmodbus reports failures as a negative return with errno set: Modbus
// exception responses are device rejections, framing errors are protocol
// violations, and a response timeout keeps its POSIX class.
SdkError ClassifyModbusFailure() {
#ifdef GHAND_NO_LIBMODBUS
  return SdkError::TRANSPORT_ERROR;
#else
  switch (errno) {
    case ETIMEDOUT:
      return SdkError::TIMEOUT;
    case EMBXILFUN:
    case EMBXILADD:
    case EMBXILVAL:
    case EMBXSFAIL:
    case EMBXACK:
    case EMBXSBUSY:
    case EMBXNACK:
    case EMBXMEMPAR:
    case EMBXGPATH:
    case EMBXGTAR:
      return SdkError::DEVICE_REJECTED;
    case EMBBADCRC:
    case EMBBADDATA:
    case EMBBADEXC:
    case EMBUNKEXC:
    case EMBMDATA:
    case EMBBADSLAVE:
      return SdkError::PROTOCOL_ERROR;
    default:
      return SdkError::TRANSPORT_ERROR;
  }
#endif
}

SdkError CheckModbusCount(int rc, int expected) {
  if (rc == expected) return SdkError::OK;
  return ClassifyModbusFailure();
}

}  // namespace

#ifdef _WIN32
namespace {

std::string ByteArrayString(const BYTE* data, size_t size) {
  std::string result;
  for (size_t i = 0; i < size && data[i] != 0; ++i) {
    result.push_back(static_cast<char>(data[i]));
  }
  return result;
}

bool IsLikelyUsbSerialAdapter(const std::string& name) {
  std::string upper_name = name;
  std::transform(upper_name.begin(), upper_name.end(), upper_name.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::toupper(c));
                 });

  return upper_name.find("USB") != std::string::npos ||
         upper_name.find("CH340") != std::string::npos ||
         upper_name.find("CP210") != std::string::npos ||
         upper_name.find("FTDI") != std::string::npos ||
         upper_name.find("WCH") != std::string::npos;
}

bool ParseWindowsComPort(const std::string& name, int* port_number) {
  if (name.size() <= 3) return false;
  if (std::toupper(static_cast<unsigned char>(name[0])) != 'C' ||
      std::toupper(static_cast<unsigned char>(name[1])) != 'O' ||
      std::toupper(static_cast<unsigned char>(name[2])) != 'M') {
    return false;
  }

  int value = 0;
  for (size_t i = 3; i < name.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(name[i]))) return false;
    value = value * 10 + (name[i] - '0');
  }
  if (port_number) *port_number = value;
  return true;
}

std::string NormalizeWindowsComPort(const std::string& name) {
  int port_number = 0;
  if (ParseWindowsComPort(name, &port_number) && port_number >= 10) {
    return "\\\\.\\" + name;
  }
  return name;
}

}  // namespace
#endif

namespace {

const uint8_t kDefaultBaudrateGear = 0x05;

bool ResolveRS485Baudrate(uint8_t baudrate_gear, int* baudrate) {
  if (baudrate == nullptr) return false;
  switch (baudrate_gear) {
    case 0x00:
      *baudrate = 57600;
      return true;
    case 0x01:
      *baudrate = 115200;
      return true;
    case 0x02:
      *baudrate = 230400;
      return true;
    case 0x03:
      *baudrate = 460800;
      return true;
    case 0x04:
      *baudrate = 921600;
      return true;
    case 0x05:
      *baudrate = 1000000;
      return true;
    default:
      return false;
  }
}

void AddUniqueAdapter(std::map<std::string, std::string>* adapters,
                      const std::string& path, const std::string& desc) {
  if (path.empty() || adapters->find(path) != adapters->end()) return;
  (*adapters)[path] = desc;
}

#ifndef _WIN32
void AddLinuxSerialById(std::map<std::string, std::string>* adapters) {
  const std::string dir_path = "/dev/serial/by-id";
  DIR* dir = opendir(dir_path.c_str());
  if (!dir) return;

  struct dirent* entry = nullptr;
  while ((entry = readdir(dir)) != nullptr) {
    std::string name(entry->d_name);
    if (name == "." || name == "..") continue;
    AddUniqueAdapter(adapters, dir_path + "/" + name, name);
  }
  closedir(dir);
}

void LogLinuxSerialHint(const std::string& device_name) {
  GHAND_LOG_ERROR("Failed to open RS485 serial port "
                  << device_name
                  << ". On Linux, verify the device exists and the user has "
                     "permission, for example: ls -l "
                  << device_name
                  << "; sudo usermod -aG dialout $USER; then log in again.");
}
#endif

}  // namespace

RS485Comm::RS485Comm(const ProductConfig& config) : config_(config) {}

RS485Comm::~RS485Comm() { Disconnect(); }

std::map<std::string, std::string> RS485Comm::SearchAdapters() {
  std::map<std::string, std::string> adapters;

#ifdef _WIN32
  HDEVINFO hDevInfo =
      SetupDiGetClassDevs(&GUID_DEVINTERFACE_COMPORT, nullptr, nullptr,
                          DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (hDevInfo != INVALID_HANDLE_VALUE) {
    SP_DEVINFO_DATA devInfoData;
    devInfoData.cbSize = sizeof(SP_DEVINFO_DATA);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(hDevInfo, i, &devInfoData); ++i) {
      BYTE friendly[256] = {};
      DWORD dataType = 0, reqSize = 0;
      if (SetupDiGetDeviceRegistryPropertyA(
              hDevInfo, &devInfoData, SPDRP_FRIENDLYNAME, &dataType, friendly,
              sizeof(friendly), &reqSize)) {
        std::string name = ByteArrayString(friendly, sizeof(friendly));
        size_t lp = name.find('(');
        size_t rp = name.find(')', lp);
        if (lp != std::string::npos && rp != std::string::npos && rp > lp + 1) {
          if (!IsLikelyUsbSerialAdapter(name)) continue;
          std::string port = name.substr(lp + 1, rp - lp - 1);
          adapters[port] = name;
        }
      }
    }
    SetupDiDestroyDeviceInfoList(hDevInfo);
  }
#else
  AddLinuxSerialById(&adapters);
  const char* tty_dirs[] = {"/dev/"};
  for (const char* dir : tty_dirs) {
    DIR* d = opendir(dir);
    if (!d) continue;
    struct dirent* entry;
    while ((entry = readdir(d)) != nullptr) {
      std::string name(entry->d_name);
      if (name.find("ttyUSB") == 0 || name.find("ttyACM") == 0 ||
          name.find("ttyAMA") == 0 || name.find("tty.SLAB") == 0 ||
          name.find("tty.wch") == 0) {
        std::string path = std::string(dir) + name;
        AddUniqueAdapter(&adapters, path, path);
      }
    }
    closedir(d);
  }
#endif

  return adapters;
}

void RS485Comm::UpdateConfig(const ProductConfig& config) {
  StopPoll();
  {
    std::lock_guard<std::mutex> lock(command_mutex_);
    config_ = config;
    joint_modes_.clear();
    hand_modes_.clear();
  }
  if (IsConnected()) EnsurePollStarted();
}

int RS485Comm::ReadInputRegisters(uint16_t slave, int addr, int count,
                                  uint16_t* dest) {
  modbus_set_slave(ctx_, slave);
  return modbus_read_input_registers(ctx_, addr, count, dest);
}

int RS485Comm::ReadHoldingRegisters(uint16_t slave, int addr, int count,
                                    uint16_t* dest) {
  modbus_set_slave(ctx_, slave);
  return modbus_read_registers(ctx_, addr, count, dest);
}

int RS485Comm::WriteRegister(uint16_t slave, int addr, uint16_t value) {
  modbus_set_slave(ctx_, slave);
  return modbus_write_register(ctx_, addr, value);
}

int RS485Comm::WriteRegisters(uint16_t slave, int addr, int count,
                              const uint16_t* data) {
  modbus_set_slave(ctx_, slave);
  return modbus_write_registers(ctx_, addr, count, data);
}

SdkError RS485Comm::SetSlaveId(uint16_t slave, uint8_t new_slave_id) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || new_slave_id == 0 || new_slave_id > 0x3F ||
      TargetSlaves(slave).empty())
    return SdkError::INVALID_ARGUMENT;
  if (slave == new_slave_id) return SdkError::OK;
  if (!TargetSlaves(new_slave_id).empty()) return SdkError::INVALID_ARGUMENT;
  std::lock_guard<std::mutex> command_lock(command_mutex_);
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  SdkError error = CheckModbusCount(
      WriteRegister(slave, protocol::kSlaveIdRegister,
                    (new_slave_id << 8) | 1), 1);
  if (error != SdkError::OK) return error;
  error = WaitInputResult(new_slave_id, protocol::kSetSlaveIdResultRegister);
  if (error != SdkError::OK) return error;
  std::lock_guard<std::mutex> hands_lock(hands_mutex_);
  auto hand = hands_[slave];
  hands_.erase(slave);
  hand.slave_index = new_slave_id;
  hands_[new_slave_id] = hand;
  hand_modes_[new_slave_id] = hand_modes_[slave];
  hand_modes_.erase(slave);
  joint_modes_[new_slave_id] = std::move(joint_modes_[slave]);
  joint_modes_.erase(slave);
  tactile_open_hands_[new_slave_id] = tactile_open_hands_[slave];
  tactile_open_hands_.erase(slave);
  return SdkError::OK;
}

bool RS485Comm::ProbeLite1Slave(uint16_t sid) {
  uint16_t hand_type = 0;
  if (ReadInputRegisters(sid, protocol::kHandTypeRegister,
                         1, &hand_type) != 1) return false;
  const uint8_t type = static_cast<uint8_t>(hand_type & 0xFF);
  return type == 1 || type == 2;
}

bool RS485Comm::ProbeSlave(uint16_t sid) {
  if (config_.product_type == ProductType::GHandLite1) {
    return ProbeLite1Slave(sid);
  }

  uint16_t value = 0;
  if (ReadHoldingRegisters(sid, protocol::kSlaveIdRegister, 1, &value) != 1) return false;
  if (WriteRegister(sid, protocol::kConnectionControlRegister, 1) == 1 &&
      WaitConnectionState([this, sid](uint16_t* value) {
        return ReadInputRegisters(sid, protocol::kConnectionStateRegister, 1,
                                  value) == 1;
      }) &&
      WaitInputResult(sid, protocol::kConnectResultRegister) == SdkError::OK) {
    return true;
  }
  return false;
}

void RS485Comm::CloseContext() {
  if (ctx_ == nullptr) return;
  modbus_close(ctx_);
  modbus_free(ctx_);
  ctx_ = nullptr;
}

int RS485Comm::Connect(const std::string& device_name, uint8_t slave_id,
                       uint8_t baudrate_gear) {
  if (IsConnected()) return 0;
  GHAND_LOG_INFO("RS485 connecting to: " << device_name);

#ifdef _WIN32
  std::string port_name = NormalizeWindowsComPort(device_name);
#else
  std::string port_name = device_name;
  if (port_name.empty()) {
    std::map<std::string, std::string> adapters = SearchAdapters();
    if (adapters.empty()) {
      GHAND_LOG_ERROR("No RS485 serial adapters found");
      return -1;
    }
    port_name = adapters.begin()->first;
  }
#endif

  const uint16_t slave_ids[] = {
      slave_id == 0 ? uint16_t{0x31} : uint16_t{slave_id}, 0x32};
  const int slave_id_count = slave_id == 0 ? 2 : 1;
  int baud_rate = 0;
  if (!ResolveRS485Baudrate(baudrate_gear, &baud_rate)) {
    GHAND_LOG_ERROR("Invalid RS485 baudrate gear: 0x"
                    << std::hex << static_cast<int>(baudrate_gear) << std::dec);
    return -1;
  }

  ctx_ = modbus_new_rtu(port_name.c_str(), baud_rate, 'N', 8, 1);
  if (!ctx_) {
    const int err = errno;
    GHAND_LOG_ERROR("Failed to create Modbus RTU context: errno="
                    << err << ", " << modbus_strerror(err));
    return -1;
  }

  if (modbus_set_response_timeout(ctx_, 0, 500000) == -1) {
    const int err = errno;
    GHAND_LOG_ERROR("Failed to set response timeout: errno="
                    << err << ", " << modbus_strerror(err));
  }

  if (modbus_connect(ctx_) == -1) {
    const int err = errno;
    GHAND_LOG_ERROR("modbus_connect failed on "
                    << device_name << " at " << baud_rate
                    << " baud: errno=" << err << ", " << modbus_strerror(err));
#ifndef _WIN32
    LogLinuxSerialHint(port_name);
#endif
    modbus_free(ctx_);
    ctx_ = nullptr;
    return -2;
  }

  GHAND_LOG_INFO("Serial port opened successfully: " << device_name << " at "
                                                     << baud_rate << " baud");
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  for (int i = 0; i < slave_id_count; ++i) {
    const uint16_t sid = slave_ids[i];
    if (ProbeSlave(sid)) {
      connected_.store(true);
      ConnectedHand hand;
      hand.slave_index = sid;
      hand.device_info = GetDeviceInfo(sid);
      hand.hand_type = GetHandType(sid);
      hands_[sid] = hand;
    }
  }

  if (!hands_.empty()) {
    if (HasCallbacks()) EnsurePollStarted();
    return 0;
  }
  CloseContext();

  GHAND_LOG_ERROR("Failed to connect to RS485 device: " << device_name);
  return -2;
}

int RS485Comm::Disconnect() {
  StopPoll();

  {
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    if (ctx_ && IsConnected() &&
        config_.product_type != ProductType::GHandLite1) {
      for (uint16_t slave : TargetSlaves(0)) {
        WriteRegister(slave, protocol::kConnectionControlRegister, 2);
      }
    }
    CloseContext();
  }

  connected_.store(false);
  {
    std::lock_guard<std::mutex> lock(hands_mutex_);
    hands_.clear();
    tactile_open_hands_.clear();
  }
  joint_modes_.clear();
  hand_modes_.clear();
  return 0;
}

// Device info

DeviceInfo RS485Comm::GetDeviceInfo(uint16_t slave) {
  DeviceInfo info;
  if (!IsConnected()) return info;
  std::vector<uint8_t> bytes;
  if (ReadInputRegistersBytes(slave, protocol::kDeviceNameRegister,
                              8, &bytes) == SdkError::OK)
    info.device_name = ParseDeviceName(bytes.data(), bytes.size());
  if (ReadInputRegistersBytes(slave, protocol::kSerialNumberRegister,
                              10, &bytes) == SdkError::OK)
    info.serial_number = ParseAsciiSerialNumber(bytes.data(), bytes.size());
  auto version = [this, slave](int addr) -> std::string {
    std::vector<uint8_t> bytes;
    if (ReadInputRegistersBytes(slave, addr, 1, &bytes) != SdkError::OK ||
        bytes.size() < 2)
      return "N/A";
    return ParsePackedFirmwareVersion(
        static_cast<uint16_t>((bytes[0] << 8) | bytes[1]));
  };
  const bool lite1 = config_.product_type == ProductType::GHandLite1;
  if (lite1) {
    info.software_version = version(protocol::kSoftwareVersionRegister);
    info.tactile_sensor_version =
        version(protocol::kTactileSensorVersionRegister);
    info.motor_driver_version = version(protocol::kMotorDriverVersionRegister);
    info.firmware_package_version =
        version(protocol::kFirmwarePackageVersionRegister);
  } else {
    info.software_version = version(protocol::kSoftwareVersionRegister);
    info.position_sensor_version =
        version(protocol::kPositionSensorVersionRegister);
    info.tactile_sensor_version =
        version(protocol::kTactileSensorVersionRegister);
    info.motor_driver_version = version(protocol::kMotorDriverVersionRegister);
    info.firmware_package_version =
        version(protocol::kFirmwarePackageVersionRegister);
    info.thumb_tactile_sensor_version =
        version(protocol::kThumbTactileVersionRegister);
    info.finger_tactile_sensor_version =
        version(protocol::kFingerTactileVersionRegister);
  }
  return info;
}

HandType RS485Comm::GetHandType(uint16_t slave) {
  if (!IsConnected()) return HandType::NONE;

  std::vector<uint8_t> bytes;
  if (ReadInputRegistersBytes(slave, protocol::kHandTypeRegister,
                              1, &bytes) != SdkError::OK) {
    GHAND_LOG_ERROR("Failed to read hand type");
    return HandType::NONE;
  }
  uint8_t type = ParseHandType(bytes.data(), bytes.size());
  if (type == 1) return HandType::LEFT_HAND;
  if (type == 2) return HandType::RIGHT_HAND;
  return HandType::NONE;
}

// Motion control

SdkError RS485Comm::MoveJoints(uint16_t slave,
                               const std::vector<JointCommand>& joints,
                               HandControlMode mode) {
  if (slave == 0) {
    auto ids = TargetSlaves(0);
    if (ids.empty()) return SdkError::NOT_CONNECTED;
    SdkError first_error = SdkError::OK;
    for (uint16_t id : ids) {
      const SdkError error = MoveJoints(id, joints, mode);
      if (error != SdkError::OK && first_error == SdkError::OK) {
        first_error = error;
      }
    }
    return first_error;
  }
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (TargetSlaves(slave).empty()) return SdkError::INVALID_ARGUMENT;
  if (joints.empty()) return SdkError::INVALID_ARGUMENT;
  std::lock_guard<std::mutex> command_lock(command_mutex_);
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  modbus_set_slave(ctx_, slave);
  auto data = EncodeHandCommand(joints, mode, config_, joint_modes_[slave], true);
  const SdkError error =
      CheckModbusCount(WriteRegisters(slave, config_.mode_register,
                                      static_cast<int>(data.size()),
                                      data.data()),
                       static_cast<int>(data.size()));
  if (error != SdkError::OK) return error;
  hand_modes_[slave] = mode;
  for (const auto& joint : joints) {
    if (!config_.joint_limits.count(joint.id)) continue;
    joint_modes_[slave][joint.id] =
        static_cast<HandControlMode>(joint.control_mode);
  }
  return SdkError::OK;
}

SdkError RS485Comm::SetBaudrateConfig(uint16_t slave, uint8_t baudrate_gear) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).empty() || baudrate_gear > 5)
    return SdkError::INVALID_ARGUMENT;
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  modbus_set_slave(ctx_, slave);
  const SdkError error = CheckModbusCount(
      WriteRegister(slave, protocol::kBaudrateConfigRegister,
                    (baudrate_gear << 8) | 1),
      1);
  if (error != SdkError::OK) return error;
  return WaitInputResult(slave, protocol::kSetBaudrateResultRegister);
}

SdkError RS485Comm::Stop(uint16_t slave) {
  if (slave == 0) {
    auto ids = TargetSlaves(0);
    if (ids.empty()) return SdkError::NOT_CONNECTED;
    SdkError first_error = SdkError::OK;
    for (uint16_t id : ids) {
      const SdkError error = Stop(id);
      if (error != SdkError::OK && first_error == SdkError::OK) {
        first_error = error;
      }
    }
    return first_error;
  }
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (TargetSlaves(slave).empty()) return SdkError::INVALID_ARGUMENT;
  std::lock_guard<std::mutex> command_lock(command_mutex_);
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  modbus_set_slave(ctx_, slave);
  SdkError error =
      CheckModbusCount(WriteRegister(slave, config_.mode_register,
                                     0x0100 |
                                         static_cast<uint8_t>(
                                             hand_modes_[slave])),
                       1);
  if (error != SdkError::OK) return error;
  for (JointId id : config_.valid_joints) {
    if (!config_.joint_limits.count(id)) continue;
    uint16_t address = 0;
    if (!GetJointControlAddress(config_, id, &address)) {
      return SdkError::CONFIG_ERROR;
    }
    uint16_t value =
        0x0200 | static_cast<uint8_t>(joint_modes_[slave][id]);
    error = CheckModbusCount(WriteRegister(slave, address, value), 1);
    if (error != SdkError::OK) return error;
  }
  return SdkError::OK;
}

SdkError RS485Comm::DisableHand(uint16_t slave) {
  if (slave == 0) {
    auto ids = TargetSlaves(0);
    if (ids.empty()) return SdkError::NOT_CONNECTED;
    SdkError first_error = SdkError::OK;
    for (uint16_t id : ids) {
      const SdkError error = DisableHand(id);
      if (error != SdkError::OK && first_error == SdkError::OK) {
        first_error = error;
      }
    }
    return first_error;
  }
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (TargetSlaves(slave).empty()) return SdkError::INVALID_ARGUMENT;
  std::lock_guard<std::mutex> command_lock(command_mutex_);
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  modbus_set_slave(ctx_, slave);
  return CheckModbusCount(
      WriteRegister(slave, config_.mode_register,
                    static_cast<uint8_t>(hand_modes_[slave])),
      1);
}

SdkError RS485Comm::AccessParameters(uint16_t slave, int command_addr,
                                     int parameter_addr,
                                     std::vector<uint16_t>* values, bool write) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).empty() || !values || values->empty())
    return SdkError::INVALID_ARGUMENT;
  if (config_.product_type != ProductType::GHand5)
    return SdkError::NOT_SUPPORTED;
  std::lock_guard<std::mutex> command_lock(command_mutex_);
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  const int count = static_cast<int>(values->size());
  // PID command 0x0021 uses input mailbox 0x102B.
  const int mailbox_addr = command_addr + protocol::kCommandResultRegisterOffset;
  uint16_t baseline = 0;
  SdkError error = CheckModbusCount(
      ReadInputRegisters(slave, mailbox_addr, 1, &baseline), 1);
  if (error != SdkError::OK) return error;
  if (write) {
    error = CheckModbusCount(
        WriteRegisters(slave, parameter_addr, count, values->data()), count);
    if (error != SdkError::OK) return error;
    std::vector<uint16_t> readback(count);
    error = CheckModbusCount(
        ReadHoldingRegisters(slave, parameter_addr, count, readback.data()),
        count);
    if (error != SdkError::OK) return error;
    if (readback != *values) return SdkError::PROTOCOL_ERROR;
  }
  error =
      CheckModbusCount(WriteRegister(slave, command_addr, write ? 1 : 2), 1);
  if (error != SdkError::OK) return error;
  error = WaitInputResult(slave, mailbox_addr, baseline);
  if (error != SdkError::OK) return error;
  if (write) return SdkError::OK;
  std::vector<uint16_t> readback(count);
  error = CheckModbusCount(
      ReadHoldingRegisters(slave, parameter_addr, count, readback.data()),
      count);
  if (error != SdkError::OK) return error;
  *values = std::move(readback);
  return SdkError::OK;
}

SdkError RS485Comm::GetPidParameters(uint16_t slave,
                                     std::vector<uint16_t>* values) {
  if (!values) return SdkError::INVALID_ARGUMENT;
  std::vector<uint16_t> parameters(39);
  const SdkError error =
      AccessParameters(slave, protocol::kPidCommandRegister,
                          protocol::kPidParametersRegister, &parameters, false);
  if (error != SdkError::OK) return error;
  *values = std::move(parameters);
  return SdkError::OK;
}

SdkError RS485Comm::SetPidParameters(uint16_t slave,
                                     const std::vector<uint16_t>& values) {
  if (values.size() != 39) return SdkError::INVALID_ARGUMENT;
  auto parameters = values;
  return AccessParameters(slave, protocol::kPidCommandRegister,
                          protocol::kPidParametersRegister, &parameters, true);
}

// System operations

SdkError RS485Comm::ClearFault(uint16_t slave) {
  if (slave == 0) {
    auto ids = TargetSlaves(0);
    if (ids.empty()) return SdkError::NOT_CONNECTED;
    SdkError first_error = SdkError::OK;
    for (uint16_t id : ids) {
      const SdkError error = ClearFault(id);
      if (error != SdkError::OK && first_error == SdkError::OK) {
        first_error = error;
      }
    }
    return first_error;
  }
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (TargetSlaves(slave).empty()) return SdkError::INVALID_ARGUMENT;
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  modbus_set_slave(ctx_, slave);
  uint16_t baseline = 0;
  int previous = -1;
  if (ReadInputRegisters(slave, protocol::kClearFaultResultRegister, 1,
                         &baseline) == 1)
    previous = baseline;
  const SdkError error =
      CheckModbusCount(WriteRegister(slave, protocol::kClearFaultRegister, 0x0001), 1);
  if (error != SdkError::OK) return error;
  return WaitInputResult(slave, protocol::kClearFaultResultRegister, previous);
}

// Tactile sensor

SdkError RS485Comm::OpenTactile(uint16_t slave) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).size() != 1)
    return SdkError::INVALID_ARGUMENT;
  const SdkError error = WriteTactileControl(slave, 1);
  if (error != SdkError::OK) return error;
  std::lock_guard<std::mutex> lock(hands_mutex_);
  tactile_open_hands_[slave] = true;
  return SdkError::OK;
}

SdkError RS485Comm::CloseTactile(uint16_t slave) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).size() != 1)
    return SdkError::INVALID_ARGUMENT;
  const SdkError error = WriteTactileControl(slave, 2);
  if (error != SdkError::OK) return error;
  std::lock_guard<std::mutex> lock(hands_mutex_);
  tactile_open_hands_[slave] = false;
  return SdkError::OK;
}

SdkError RS485Comm::ZeroTactile(uint16_t slave) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).size() != 1)
    return SdkError::INVALID_ARGUMENT;
  return WriteTactileControl(slave, 4);
}

SdkError RS485Comm::WriteTactileControl(uint16_t slave, uint16_t command) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  modbus_set_slave(ctx_, slave);
  int previous = -1;
  uint16_t baseline = 0;
  if (ReadInputRegisters(slave, protocol::kTactileControlResultRegister, 1,
                         &baseline) == 1)
    previous = baseline;
  const SdkError error = CheckModbusCount(
      WriteRegister(slave, config_.tactile_control_register, command), 1);
  if (error != SdkError::OK) return error;
  return WaitInputResult(slave, protocol::kTactileControlResultRegister, previous);
}

SdkError RS485Comm::WaitInputResult(uint16_t slave, int addr, int baseline) {
  return WaitCommandMailbox(
      [this, addr, slave](uint16_t* value) {
        return ReadInputRegisters(slave, addr, 1, value) == 1;
      },
      baseline);
}

// Data retrieval

SdkError RS485Comm::ReadInputRegistersBytes(uint16_t slave, int addr, int count,
                                            std::vector<uint8_t>* bytes) {
  if (!ctx_) return SdkError::NOT_CONNECTED;
  if (bytes == nullptr) return SdkError::INVALID_ARGUMENT;

  std::lock_guard<std::mutex> io_lock(io_mutex_);
  modbus_set_slave(ctx_, slave);
  std::vector<uint16_t> regs(count);
  const SdkError error =
      CheckModbusCount(ReadInputRegisters(slave, addr, count, regs.data()),
                       count);
  if (error != SdkError::OK) return error;
  *bytes = RegistersToBytes(regs);
  return SdkError::OK;
}

std::vector<JointData> RS485Comm::GetJoints(uint16_t slave) {
  if (!IsConnected() || config_.valid_joints.empty()) return {};

  uint16_t start_addr = 0;
  int count = 0;
  if (!GetJointInputSpan(config_, &start_addr, &count)) return {};

  std::lock_guard<std::mutex> io_lock(io_mutex_);
  modbus_set_slave(ctx_, slave);
  std::vector<uint16_t> regs(count);
  if (ReadInputRegisters(slave, start_addr, count, regs.data()) != count) {
    GHAND_LOG_ERROR("Failed to read joint registers");
    return {};
  }

  return ParseJoints(regs.data(), regs.size(), config_, start_addr);
}

HandData RS485Comm::GetHandInfo(uint16_t slave, bool* ok) {
  if (ok) *ok = false;
  if (!IsConnected()) return HandData{};

  if (config_.joint_command_format == JointCommandFormat::UNSPECIFIED) return HandData{};
  const int register_count = static_cast<int>(
      HandFeedbackBytes(config_.hand_feedback_format) / 2);

  std::lock_guard<std::mutex> io_lock(io_mutex_);
  modbus_set_slave(ctx_, slave);
  uint16_t regs[14] = {0};
  if (ReadInputRegisters(slave, protocol::kHandFeedbackRegister,
                         register_count, regs) !=
      register_count) {
    GHAND_LOG_ERROR("Failed to read hand info registers");
    return HandData{};
  }
  if (ok) *ok = true;
  return ParseHandInfo(regs, register_count, config_.hand_feedback_format);
}

std::map<TactileSensorId, TactileData> RS485Comm::GetTactileData(
    uint16_t slave) {
  std::map<TactileSensorId, TactileData> data;
  if (!IsConnected() || !config_.has_tactile) return data;

  std::lock_guard<std::mutex> io_lock(io_mutex_);
  modbus_set_slave(ctx_, slave);
  uint16_t regs[16] = {0};
  if (ReadInputRegisters(slave, protocol::kTactileFeedbackRegister,
                         16, regs) != 16) {
    GHAND_LOG_ERROR("Failed to read tactile registers");
    return data;
  }

  int current_addr = protocol::kTactileFeedbackRegister + 16;
  for (size_t i = 0; i < config_.tactile_regions.size(); ++i) {
    const auto& region = config_.tactile_regions[i];
    int dist_regs = (region.sensor_count * 3 + 1) / 2;
    std::vector<uint16_t> dist_data(dist_regs);
    if (ReadInputRegisters(slave, current_addr, dist_regs, dist_data.data()) !=
        dist_regs) return {};
    current_addr += dist_regs;
    data.emplace(static_cast<TactileSensorId>(i),
                 ParseTactileRegion(regs, static_cast<int>(i), dist_data,
                                    region.sensor_count));
  }

  return data;
}

// Callbacks

void RS485Comm::SetJointsCallback(JointsCallback cb) {
  bool active = false;
  {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    joints_cb_ = cb;
    active = static_cast<bool>(joints_cb_) ||
             static_cast<bool>(hand_state_cb_) ||
             static_cast<bool>(tactile_cb_);
  }
  if (active && IsConnected())
    EnsurePollStarted();
  else if (!active)
    StopPoll();
}

void RS485Comm::SetHandDataCallback(HandStateCallback cb) {
  bool active = false;
  {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    hand_state_cb_ = cb;
    active = static_cast<bool>(joints_cb_) ||
             static_cast<bool>(hand_state_cb_) ||
             static_cast<bool>(tactile_cb_);
  }
  if (active && IsConnected())
    EnsurePollStarted();
  else if (!active)
    StopPoll();
}

void RS485Comm::SetTactileDataCallback(TactileDataCallback cb) {
  bool active = false;
  {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    tactile_cb_ = cb;
    active = static_cast<bool>(joints_cb_) ||
             static_cast<bool>(hand_state_cb_) ||
             static_cast<bool>(tactile_cb_);
  }
  if (active && IsConnected())
    EnsurePollStarted();
  else if (!active)
    StopPoll();
}

// Firmware update

FirmwareUpdateError RS485Comm::BootUpdate(const std::string& filename,
                                          std::function<void(int)> progress) {
  (void)filename;
  (void)progress;
  GHAND_LOG_WARNING("BootUpdate not supported on RS485");
  return FirmwareUpdateError::NOT_SUPPORTED;
}

bool RS485Comm::QueryFirmwareUpdateResults(FirmwareUpdateResults* results) {
  (void)results;
  return false;
}

// Polling subscription

bool RS485Comm::HasCallbacks() {
  std::lock_guard<std::mutex> lock(cb_mutex_);
  return static_cast<bool>(joints_cb_) || static_cast<bool>(hand_state_cb_) ||
         static_cast<bool>(tactile_cb_);
}

void RS485Comm::EnsurePollStarted() {
  if (!poll_thread_.joinable()) {
    poll_stop_.store(false);
    poll_thread_ = std::thread(&RS485Comm::PollLoop, this);
  }
}

void RS485Comm::StopPoll() {
  poll_stop_.store(true);
  if (poll_thread_.joinable()) {
    poll_thread_.join();
  }
}

void RS485Comm::PollLoop() {
  while (!poll_stop_.load()) {
    JointsCallback joints;
    HandStateCallback state;
    TactileDataCallback tactile;
    {
      std::lock_guard<std::mutex> lock(cb_mutex_);
      joints = joints_cb_;
      state = hand_state_cb_;
      tactile = tactile_cb_;
    }
    if (IsConnected())
      for (const auto& hand : GetConnectedHands()) {
        uint16_t slave = hand.slave_index;
        DeviceData feedback;
        HandRuntimeState machine = HandRuntimeState::INITIALIZED;
        const bool state_read =
            GetHandStateMachine(slave, &machine) == SdkError::OK;
        // Fail-open: only a confirmed self-test suppresses feedback. A failed
        // state read must not drop otherwise valid joints/tactile data.
        const bool read_feedback =
            !state_read || machine != HandRuntimeState::POWER_ON_SELF_TEST;
        if (state) {
          bool valid = false;
          if (read_feedback) feedback.hand = GetHandInfo(slave, &valid);
          InvokeCallback("RS485", "hand-state", state, slave,
                         valid ? &feedback.hand : nullptr,
                         state_read ? &machine : nullptr);
        }
        if (!read_feedback) continue;
        if (joints && !config_.valid_joints.empty()) {
          feedback.joints = GetJoints(slave);
          if (!feedback.joints.empty()) {
            InvokeCallback("RS485", "joints", joints, slave, feedback.joints);
          }
        }
        bool enabled = false;
        {
          std::lock_guard<std::mutex> lock(hands_mutex_);
          enabled = tactile_open_hands_[slave];
        }
        if (enabled && tactile) {
          feedback.tactile = GetTactileData(slave);
          if (feedback.tactile.size() == config_.tactile_regions.size()) {
            InvokeCallback("RS485", "tactile", tactile, slave, feedback.tactile);
          }
        }
      }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

SdkError RS485Comm::GetHandStateMachine(uint16_t slave,
                                        HandRuntimeState* state) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).empty() || state == nullptr)
    return SdkError::INVALID_ARGUMENT;
  std::vector<uint8_t> bytes;
  const SdkError error = ReadInputRegistersBytes(
      slave, protocol::kHandRuntimeStateRegister, 1, &bytes);
  if (error != SdkError::OK) return error;
  if (bytes.size() < 2) return SdkError::PROTOCOL_ERROR;
  *state = static_cast<HandRuntimeState>(bytes[1]);
  return SdkError::OK;
}

std::vector<ConnectedHand> RS485Comm::GetConnectedHands() {
  std::lock_guard<std::mutex> lock(hands_mutex_);
  std::vector<ConnectedHand> result;
  for (const auto& hand : hands_) result.push_back(hand.second);
  return result;
}
std::vector<uint16_t> RS485Comm::TargetSlaves(uint16_t slave) {
  std::lock_guard<std::mutex> lock(hands_mutex_);
  std::vector<uint16_t> result;
  for (const auto& hand : hands_)
    if (slave == 0 || slave == hand.first) result.push_back(hand.first);
  return result;
}

}  // namespace internal
}  // namespace ghand
