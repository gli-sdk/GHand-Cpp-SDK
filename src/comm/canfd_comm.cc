// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#include "canfd_comm.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <map>
#include <sstream>
#include <thread>

#include "callback_guard.h"
#include "ghand/logging.h"
#include "logging_macros.h"
#include "protocol_constants.h"
#include "register_codec.h"

namespace ghand {
namespace internal {


struct CANFDBaudrateConfig {
  uint32_t bitrate;
  uint8_t bitrate_sample_point;
  uint32_t dbitrate;
  uint8_t dbitrate_sample_point;
};

static bool ResolveCANFDBaudrateConfig(uint8_t baudrate_gear,
                                       CANFDBaudrateConfig* config) {
  if (config == nullptr) return false;
  switch (static_cast<CANFDBitTiming>(baudrate_gear)) {
    case CANFDBitTiming::TIMING_500K_800K:
      *config = CANFDBaudrateConfig{500000, 80, 800000, 80};
      return true;
    case CANFDBitTiming::TIMING_500K_1M:
      *config = CANFDBaudrateConfig{500000, 80, 1000000, 75};
      return true;
    case CANFDBitTiming::TIMING_500K_2M:
      *config = CANFDBaudrateConfig{500000, 80, 2000000, 80};
      return true;
    case CANFDBitTiming::TIMING_500K_4M:
      *config = CANFDBaudrateConfig{500000, 80, 4000000, 80};
      return true;
    case CANFDBitTiming::TIMING_1M_1M:
      *config = CANFDBaudrateConfig{1000000, 75, 1000000, 75};
      return true;
    case CANFDBitTiming::TIMING_1M_2M:
      *config = CANFDBaudrateConfig{1000000, 75, 2000000, 80};
      return true;
    case CANFDBitTiming::TIMING_1M_4M:
      *config = CANFDBaudrateConfig{1000000, 75, 4000000, 80};
      return true;
    case CANFDBitTiming::TIMING_1M_5M:
      *config = CANFDBaudrateConfig{1000000, 75, 5000000, 75};
      return true;
    default:
      return false;
  }
}

CANFDComm::CANFDComm(const ProductConfig& config)
    : driver_(CreateCANFDDriver()), config_(config) {}

CANFDComm::~CANFDComm() { Disconnect(); }

// Frame I/O

bool CANFDComm::SendFrame(uint32_t can_id, const uint8_t* data, uint8_t len) {
  if (!driver_) {
    return false;
  }

  if (len > 64) return false;
  const auto frame = canfd::EncodeFrame(can_id, data, len);

  if (driver_->Send(frame) == 0) {
    return true;
  }
  return false;
}

bool CANFDComm::RecvFrame(uint32_t* can_id, uint8_t* data, uint8_t* len,
                          int timeout_ms) {
  if (!driver_) {
    return false;
  }

  canfd::Frame frame;
  if (driver_->Receive(&frame, timeout_ms) != 0) return false;

  *can_id = frame.id;
  uint8_t copy_len = frame.len;
  if (copy_len > 64) copy_len = 64;
  memcpy(data, frame.data, copy_len);
  *len = copy_len;
  return true;
}

// Modbus-over-CANFD transport

SdkError CANFDComm::ReadRegisters(uint16_t slave, int addr, int count,
                                  std::vector<uint8_t>* out_bytes,
                                  int func_code, int timeout_ms) {
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  if (!driver_) return SdkError::TRANSPORT_ERROR;
  const auto request = canfd::EncodeReadRequest(
      src_id_, static_cast<uint8_t>(slave), static_cast<uint16_t>(addr),
      static_cast<uint16_t>(count), static_cast<uint8_t>(func_code));
  if (driver_->Send(request) != 0) return SdkError::TRANSPORT_ERROR;

  canfd::ReadResponseAssembler assembler;
  auto start_time = std::chrono::steady_clock::now();

  while (true) {
    auto elapsed = std::chrono::steady_clock::now() - start_time;
    int elapsed_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
    if (elapsed_ms >= timeout_ms) {
      return SdkError::TIMEOUT;
    }

    uint32_t resp_id = 0;
    uint8_t resp_data[64];
    uint8_t resp_len = 0;
    int remaining = timeout_ms - elapsed_ms;
    if (!RecvFrame(&resp_id, resp_data, &resp_len, std::max(remaining, 10)))
      continue;

    int r_src = 0, r_dst = 0, r_ack = 0, r_fc = 0, r_start = 0, r_end = 0,
        r_toggle = 0, r_seg = 0;
    canfd::UnpackArbitration(resp_id, &r_src, &r_dst, &r_ack, &r_fc, &r_start, &r_end,
                      &r_toggle, &r_seg);

    if (r_ack != 1 || r_dst != src_id_ || r_src != slave) continue;

    // Exception response: the device answered but refused the request.
    if (r_fc == (0x80 | func_code)) {
      return SdkError::DEVICE_REJECTED;
    }
    if (r_fc != func_code) continue;

    if (assembler.Feed(r_start, r_end, r_toggle, r_seg, resp_data, resp_len,
                       count, out_bytes)) return SdkError::OK;
  }
}

SdkError CANFDComm::WriteRegisters(uint16_t slave, int addr,
                                   const std::vector<uint8_t>& data,
                                   int timeout_ms) {
  std::lock_guard<std::mutex> io_lock(io_mutex_);
  if (!driver_) return SdkError::TRANSPORT_ERROR;
  const auto frames = canfd::EncodeWriteRequest(
      src_id_, static_cast<uint8_t>(slave), static_cast<uint16_t>(addr), data);
  if (frames.empty()) return SdkError::INVALID_ARGUMENT;
  int func_code = 0;
  canfd::UnpackArbitration(frames.front().id, nullptr, nullptr, nullptr,
                          &func_code, nullptr, nullptr, nullptr, nullptr);
  for (const auto& frame : frames) {
    if (driver_->Send(frame) != 0) return SdkError::TRANSPORT_ERROR;
  }
  const auto& payload = frames.front().data;

  // Wait for single-frame response
  auto start_time = std::chrono::steady_clock::now();
  while (true) {
    auto elapsed = std::chrono::steady_clock::now() - start_time;
    int elapsed_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
    if (elapsed_ms >= timeout_ms) {
      return SdkError::TIMEOUT;
    }

    uint32_t resp_id = 0;
    uint8_t resp_data[64];
    uint8_t resp_len = 0;
    int remaining = timeout_ms - elapsed_ms;
    if (!RecvFrame(&resp_id, resp_data, &resp_len, std::max(remaining, 10)))
      continue;

    int r_src = 0, r_dst = 0, r_ack = 0, r_fc = 0, r_start = 0, r_end = 0;
    canfd::UnpackArbitration(resp_id, &r_src, &r_dst, &r_ack, &r_fc, &r_start, &r_end,
                      nullptr, nullptr);

    if (r_ack != 1 || r_dst != src_id_ || r_src != slave) continue;
    if (r_fc == (0x80 | func_code)) {
      return SdkError::DEVICE_REJECTED;
    }
    if (r_fc == func_code && r_start == 1 && r_end == 1) {
      if (resp_len < 4) return SdkError::PROTOCOL_ERROR;
      const bool echo_matches =
          resp_data[0] == payload[0] && resp_data[1] == payload[1] &&
          resp_data[2] == payload[2] && resp_data[3] == payload[3];
      return echo_matches ? SdkError::OK : SdkError::PROTOCOL_ERROR;
    }
  }
}

SdkError CANFDComm::WriteSingleRegister(uint16_t slave, int addr,
                                        uint16_t value, int timeout_ms) {
  std::vector<uint8_t> data = {static_cast<uint8_t>((value >> 8) & 0xFF),
                               static_cast<uint8_t>(value & 0xFF)};
  return WriteRegisters(slave, addr, data, timeout_ms);
}

SdkError CANFDComm::WaitInputResult(uint16_t slave, int addr, int baseline) {
  return WaitCommandMailbox(
      [this, addr, slave](uint16_t* value) {
        std::vector<uint8_t> bytes;
        if (ReadInputBytes(slave, addr, 1, &bytes) != SdkError::OK ||
            bytes.size() < 2)
          return false;
        *value = static_cast<uint16_t>((bytes[0] << 8) | bytes[1]);
        return true;
      },
      baseline);
}

// Connection management

bool CANFDComm::DetectNode(uint8_t slave_id, int timeout_ms) {
  const bool lite1_reply_is_presence =
      config_.product_type != ProductType::GHand5;
  const uint8_t candidates[] = {
      slave_id ? slave_id : static_cast<uint8_t>(0x31), 0x32};
  const int count = slave_id ? 1 : 2;
  auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    uint32_t id = 0;
    uint8_t bytes[64] = {};
    uint8_t len = 0;
    if (!RecvFrame(&id, bytes, &len, 50)) continue;
    int src, dst, ack, fc;
    canfd::UnpackArbitration(id, &src, &dst, &ack, &fc, nullptr, nullptr, nullptr,
                      nullptr);
    if (ack == 0 && fc == 0x44 && src == dst) {
      for (int i = 0; i < count; ++i)
        if (src == candidates[i]) return true;
    }
  }
  for (int i = 0; i < count; ++i) {
    uint8_t target = candidates[i];
    uint8_t probe[8] = {0, 0, 0, 1, target, 0, 0, 0};
    if (!SendFrame(canfd::PackArbitration(src_id_, target, 0, 0x44), probe, 8))
      continue;
    deadline = std::chrono::steady_clock::now() +
               std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      uint32_t id = 0;
      uint8_t bytes[64] = {};
      uint8_t len = 0;
      if (!RecvFrame(&id, bytes, &len, 50)) continue;
      int src, dst, ack, fc;
      canfd::UnpackArbitration(id, &src, &dst, &ack, &fc, nullptr, nullptr, nullptr,
                        nullptr);
      if (ack != 1 || dst != src_id_ || src != target) continue;
      if (fc == 0xC4) {
        if (lite1_reply_is_presence) return true;
        break;
      }
      if (fc == 0x44) {
        return true;
      }
    }
  }
  return false;
}

bool CANFDComm::EstablishConnection(uint8_t slave, int timeout_ms) {
  if (WriteSingleRegister(slave, protocol::kConnectionControlRegister,
                          1, timeout_ms) != SdkError::OK) {
    GHAND_LOG_WARNING("CANFD connect write failed for slave 0x"
                      << std::hex << static_cast<int>(slave) << std::dec);
    return false;
  }
  if (!WaitConnectionState([this, slave](uint16_t* value) {
        std::vector<uint8_t> bytes;
        if (ReadInputBytes(slave, protocol::kConnectionStateRegister, 1,
                           &bytes) != SdkError::OK ||
            bytes.size() < 2)
          return false;
        *value = static_cast<uint16_t>((bytes[0] << 8) | bytes[1]);
        return true;
      })) {
    GHAND_LOG_WARNING("CANFD connection state not reached for slave 0x"
                      << std::hex << static_cast<int>(slave) << std::dec);
    return false;
  }
  if (WaitInputResult(slave, protocol::kConnectResultRegister) != SdkError::OK) {
    GHAND_LOG_WARNING("CANFD connect result not successful for slave 0x"
                      << std::hex << static_cast<int>(slave) << std::dec);
    return false;
  }
  return true;
}

void CANFDComm::DeleteConnection(uint16_t slave) {
  WriteSingleRegister(slave, protocol::kConnectionControlRegister, 2, 100);
}

int CANFDComm::Connect(const std::string& device_name, uint8_t slave_id,
                       uint8_t baudrate_gear) {
  if (IsConnected()) return 0;
  if (!driver_) {
    GHAND_LOG_ERROR("CANFD driver not available");
    return -1;
  }
  if (slave_id > 0x3F) {
    GHAND_LOG_ERROR("Invalid CANFD slave ID: 0x"
                    << std::hex << static_cast<int>(slave_id) << std::dec);
    return -1;
  }

  CANFDBaudrateConfig baudrate_config = {};
  if (!ResolveCANFDBaudrateConfig(baudrate_gear, &baudrate_config)) {
    GHAND_LOG_ERROR("Invalid CANFD baudrate gear: 0x"
                    << std::hex << static_cast<int>(baudrate_gear) << std::dec);
    return -1;
  }

  int open_result = driver_->Open(device_name, baudrate_config.bitrate,
                                  baudrate_config.dbitrate,
                                  baudrate_config.bitrate_sample_point,
                                  baudrate_config.dbitrate_sample_point);
  if (open_result != 0) {
    GHAND_LOG_ERROR("Failed to open CANFD channel: " << device_name);
    if (open_result == CANFDDriver::kConfigAckTimeout ||
        open_result == CANFDDriver::kInvalidConfigAck) {
      return open_result;
    }
    return -2;
  }
  GHAND_LOG_INFO("CANFD channel opened: "
                 << device_name << " gear=0x" << std::hex
                 << static_cast<int>(baudrate_gear) << std::dec << " bitrate="
                 << baudrate_config.bitrate << "/" << baudrate_config.dbitrate);

  connected_.store(true);

  std::vector<uint8_t> detected;
  for (uint8_t id : (slave_id ? std::vector<uint8_t>{slave_id}
                              : std::vector<uint8_t>{0x31, 0x32})) {
    if (DetectNode(id, 500)) detected.push_back(id);
  }
  joint_modes_.clear();
  hand_modes_.clear();
  for (uint8_t id : detected) {
    if (!EstablishConnection(id)) continue;
    ConnectedHand hand;
    hand.slave_index = id;
    hand.device_info = GetDeviceInfo(id);
    hand.hand_type = GetHandType(id);
    {
      std::lock_guard<std::mutex> lock(hands_mutex_);
      hands_[id] = hand;
    }
  }
  if (hands_.empty()) {
    GHAND_LOG_ERROR("Failed to establish CANFD connection");
    driver_->Close();
    connected_.store(false);
    return -3;
  }

  bool should_start_poll = false;
  {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    should_start_poll = static_cast<bool>(joints_cb_) ||
                        static_cast<bool>(hand_state_cb_) ||
                        static_cast<bool>(tactile_cb_);
  }
  if (should_start_poll) {
    EnsurePollStarted();
  }
  return 0;
}

int CANFDComm::Disconnect() {
  StopPoll();

  if (connected_.load()) {
    for (uint16_t slave : TargetSlaves(0)) DeleteConnection(slave);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  {
    std::lock_guard<std::mutex> lock(hands_mutex_);
    hands_.clear();
    tactile_open_hands_.clear();
  }
  connected_.store(false);
  if (driver_) {
    driver_->Close();
  }

  return 0;
}

std::map<std::string, std::string> CANFDComm::SearchAdapters() {
  if (driver_) {
    return driver_->EnumerateAdapters();
  }
  return {};
}

void CANFDComm::UpdateConfig(const ProductConfig& config) {
  StopPoll();
  {
    std::lock_guard<std::mutex> lock(command_mutex_);
    config_ = config;
    joint_modes_.clear();
    hand_modes_.clear();
  }
  if (IsConnected()) EnsurePollStarted();
}

SdkError CANFDComm::SetSlaveId(uint16_t slave, uint8_t new_slave_id) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || new_slave_id == 0 || new_slave_id > 0x3F ||
      TargetSlaves(slave).empty())
    return SdkError::INVALID_ARGUMENT;
  if (slave == new_slave_id) return SdkError::OK;
  if (!TargetSlaves(new_slave_id).empty()) return SdkError::INVALID_ARGUMENT;
  std::lock_guard<std::mutex> command_lock(command_mutex_);
  SdkError error =
      WriteSingleRegister(slave, protocol::kSlaveIdRegister,
                          (new_slave_id << 8) | 1);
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

SdkError CANFDComm::SetBaudrateConfig(uint16_t slave, uint8_t baudrate_gear) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).empty()) {
    return SdkError::INVALID_ARGUMENT;
  }
  if (baudrate_gear > static_cast<uint8_t>(CANFDBitTiming::TIMING_1M_5M)) {
    return SdkError::INVALID_ARGUMENT;
  }
  SdkError error = WriteSingleRegister(slave, protocol::kBaudrateConfigRegister,
                                       (baudrate_gear << 8) | 1);
  if (error != SdkError::OK) return error;
  return WaitInputResult(slave, protocol::kSetBaudrateResultRegister);
}

// Device info

SdkError CANFDComm::ReadInputBytes(uint16_t slave, int addr, int count,
                                   std::vector<uint8_t>* bytes) {
  if (bytes == nullptr) return SdkError::INVALID_ARGUMENT;
  return ReadRegisters(slave, addr, count, bytes, 0x04);
}

DeviceInfo CANFDComm::GetDeviceInfo(uint16_t slave) {
  DeviceInfo info;
  if (!IsConnected()) return info;
  std::vector<uint8_t> bytes;
  if (ReadInputBytes(slave, protocol::kDeviceNameRegister,
                     8, &bytes) == SdkError::OK)
    info.device_name = ParseDeviceName(bytes.data(), bytes.size());
  if (ReadInputBytes(slave, protocol::kSerialNumberRegister,
                     10, &bytes) == SdkError::OK)
    info.serial_number = ParseAsciiSerialNumber(bytes.data(), bytes.size());
  auto version = [this, slave](int addr) -> std::string {
    std::vector<uint8_t> bytes;
    if (ReadInputBytes(slave, addr, 1, &bytes) != SdkError::OK ||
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

HandType CANFDComm::GetHandType(uint16_t slave) {
  std::vector<uint8_t> bytes;
  if (ReadInputBytes(slave, protocol::kHandTypeRegister,
                     1, &bytes) != SdkError::OK) {
    GHAND_LOG_ERROR("Failed to read hand type over CANFD");
    return HandType::NONE;
  }
  uint8_t type = ParseHandType(bytes.data(), bytes.size());
  if (type == 1) return HandType::LEFT_HAND;
  if (type == 2) return HandType::RIGHT_HAND;
  return HandType::NONE;
}

// Motion control

SdkError CANFDComm::MoveJoints(uint16_t slave,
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
  auto data = EncodeHandCommand(joints, mode, config_, joint_modes_[slave], true);
  const SdkError error =
      WriteRegisters(slave, config_.mode_register, RegistersToBytes(data));
  if (error != SdkError::OK) return error;
  hand_modes_[slave] = mode;
  for (const auto& joint : joints) {
    if (!config_.joint_limits.count(joint.id)) continue;
    joint_modes_[slave][joint.id] =
        static_cast<HandControlMode>(joint.control_mode);
  }
  return SdkError::OK;
}

SdkError CANFDComm::Stop(uint16_t slave) {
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
  SdkError error =
      WriteSingleRegister(slave, config_.mode_register,
                          0x0100 | static_cast<uint8_t>(hand_modes_[slave]));
  if (error != SdkError::OK) return error;
  for (JointId id : config_.valid_joints) {
    if (!config_.joint_limits.count(id)) continue;
    uint16_t address = 0;
    if (!GetJointControlAddress(config_, id, &address)) {
      return SdkError::CONFIG_ERROR;
    }
    uint16_t value =
        0x0200 | static_cast<uint8_t>(joint_modes_[slave][id]);
    error = WriteSingleRegister(slave, address, value);
    if (error != SdkError::OK) return error;
  }
  return SdkError::OK;
}

SdkError CANFDComm::DisableHand(uint16_t slave) {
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
  return WriteSingleRegister(slave, config_.mode_register,
                             static_cast<uint8_t>(hand_modes_[slave]));
}

SdkError CANFDComm::AccessParameters(uint16_t slave, int command_addr,
                                     int parameter_addr,
                                     std::vector<uint16_t>* values, bool write) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).empty() || !values || values->empty())
    return SdkError::INVALID_ARGUMENT;
  if (config_.product_type != ProductType::GHand5)
    return SdkError::NOT_SUPPORTED;
  std::lock_guard<std::mutex> command_lock(command_mutex_);
  const int count = static_cast<int>(values->size());
  // PID command 0x0021 uses input mailbox 0x102B.
  const int mailbox_addr = command_addr + protocol::kCommandResultRegisterOffset;
  std::vector<uint8_t> bytes;
  const SdkError read_error = ReadInputBytes(slave, mailbox_addr, 1, &bytes);
  if (read_error != SdkError::OK) return read_error;
  if (bytes.size() != 2) return SdkError::PROTOCOL_ERROR;
  const uint16_t baseline = static_cast<uint16_t>((bytes[0] << 8) | bytes[1]);
  if (write) {
    const auto encoded = RegistersToBytes(*values);
    SdkError error = WriteRegisters(slave, parameter_addr, encoded);
    if (error != SdkError::OK) return error;
    error = ReadRegisters(slave, parameter_addr, count, &bytes, 0x03);
    if (error != SdkError::OK) return error;
    if (bytes != encoded) return SdkError::PROTOCOL_ERROR;
  }
  SdkError error = WriteSingleRegister(slave, command_addr, write ? 1 : 2);
  if (error != SdkError::OK) return error;
  error = WaitInputResult(slave, mailbox_addr, baseline);
  if (error != SdkError::OK) return error;
  if (write) return SdkError::OK;
  error = ReadRegisters(slave, parameter_addr, count, &bytes, 0x03);
  if (error != SdkError::OK) return error;
  if (bytes.size() != static_cast<size_t>(count * 2))
    return SdkError::PROTOCOL_ERROR;
  std::vector<uint16_t> readback;
  for (size_t i = 0; i < bytes.size(); i += 2)
    readback.push_back(static_cast<uint16_t>((bytes[i] << 8) | bytes[i + 1]));
  *values = std::move(readback);
  return SdkError::OK;
}

SdkError CANFDComm::GetPidParameters(uint16_t slave,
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

SdkError CANFDComm::SetPidParameters(uint16_t slave,
                                     const std::vector<uint16_t>& values) {
  if (values.size() != 39) return SdkError::INVALID_ARGUMENT;
  auto parameters = values;
  return AccessParameters(slave, protocol::kPidCommandRegister,
                          protocol::kPidParametersRegister, &parameters, true);
}

// System operations

SdkError CANFDComm::ClearFault(uint16_t slave) {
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
  int previous = -1;
  std::vector<uint8_t> bytes;
  if (ReadInputBytes(slave, protocol::kClearFaultResultRegister, 1,
                     &bytes) == SdkError::OK &&
      bytes.size() >= 2)
    previous = (bytes[0] << 8) | bytes[1];
  const SdkError error =
      WriteSingleRegister(slave, protocol::kClearFaultRegister, 0x0001);
  if (error != SdkError::OK) return error;
  return WaitInputResult(slave, protocol::kClearFaultResultRegister, previous);
}

// Tactile sensor

SdkError CANFDComm::WriteTactileControl(uint16_t slave, uint16_t command) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  int previous = -1;
  std::vector<uint8_t> bytes;
  if (ReadInputBytes(slave, protocol::kTactileControlResultRegister, 1,
                     &bytes) == SdkError::OK &&
      bytes.size() >= 2)
    previous = (bytes[0] << 8) | bytes[1];
  const SdkError error =
      WriteSingleRegister(slave, config_.tactile_control_register, command);
  if (error != SdkError::OK) return error;
  return WaitInputResult(slave, protocol::kTactileControlResultRegister, previous);
}

SdkError CANFDComm::OpenTactile(uint16_t slave) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).size() != 1)
    return SdkError::INVALID_ARGUMENT;
  const SdkError error = WriteTactileControl(slave, 1);
  if (error != SdkError::OK) return error;
  std::lock_guard<std::mutex> lock(hands_mutex_);
  tactile_open_hands_[slave] = true;
  return SdkError::OK;
}

SdkError CANFDComm::CloseTactile(uint16_t slave) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).size() != 1)
    return SdkError::INVALID_ARGUMENT;
  const SdkError error = WriteTactileControl(slave, 2);
  if (error != SdkError::OK) return error;
  std::lock_guard<std::mutex> lock(hands_mutex_);
  tactile_open_hands_[slave] = false;
  return SdkError::OK;
}

SdkError CANFDComm::ZeroTactile(uint16_t slave) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).size() != 1)
    return SdkError::INVALID_ARGUMENT;
  return WriteTactileControl(slave, 4);
}

// Data retrieval

std::vector<JointData> CANFDComm::GetJoints(uint16_t slave) {
  if (!IsConnected() || config_.valid_joints.empty()) return {};

  uint16_t start_addr = 0;
  int count = 0;
  if (!GetJointInputSpan(config_, &start_addr, &count)) return {};

  std::vector<uint8_t> bytes;
  if (ReadInputBytes(slave, start_addr, count, &bytes) != SdkError::OK) {
    GHAND_LOG_ERROR("Failed to read joints over CANFD");
    return {};
  }
  std::vector<uint16_t> regs;
  regs.reserve(bytes.size() / 2);
  for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
    regs.push_back(static_cast<uint16_t>((bytes[i] << 8) | bytes[i + 1]));
  }
  return ParseJoints(regs.data(), regs.size(), config_, start_addr);
}

HandData CANFDComm::GetHandInfo(uint16_t slave, bool* ok) {
  if (ok) *ok = false;
  if (!IsConnected()) return HandData{};

  if (config_.joint_command_format == JointCommandFormat::UNSPECIFIED) return HandData{};
  const int register_count = static_cast<int>(
      HandFeedbackBytes(config_.hand_feedback_format) / 2);
  std::vector<uint8_t> bytes;
  if (ReadInputBytes(slave, protocol::kHandFeedbackRegister,
                     register_count, &bytes) !=
      SdkError::OK) {
    GHAND_LOG_ERROR("Failed to read hand info over CANFD");
    return HandData{};
  }
  std::vector<uint16_t> regs;
  for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
    regs.push_back(static_cast<uint16_t>((bytes[i] << 8) | bytes[i + 1]));
  }
  if (ok) *ok = true;
  return ParseHandInfo(regs.data(), regs.size(), config_.hand_feedback_format);
}

std::map<TactileSensorId, TactileData> CANFDComm::GetTactileData(
    uint16_t slave) {
  std::map<TactileSensorId, TactileData> data;
  if (!IsConnected() || !config_.has_tactile) return data;

  std::vector<uint8_t> bytes;
  if (ReadInputBytes(slave, protocol::kTactileFeedbackRegister,
                     16, &bytes) != SdkError::OK) {
    GHAND_LOG_ERROR("Failed to read tactile status over CANFD");
    return data;
  }
  std::vector<uint16_t> regs;
  for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
    regs.push_back(static_cast<uint16_t>((bytes[i] << 8) | bytes[i + 1]));
  }

  int current_addr = protocol::kTactileFeedbackRegister + 16;
  for (size_t i = 0; i < config_.tactile_regions.size(); ++i) {
    const auto& region = config_.tactile_regions[i];
    int dist_regs = (region.sensor_count * 3 + 1) / 2;
    std::vector<uint8_t> dist_bytes;
    if (ReadInputBytes(slave, current_addr, dist_regs, &dist_bytes) !=
        SdkError::OK) {
      GHAND_LOG_ERROR("Failed to read tactile region over CANFD");
      return data;
    }
    std::vector<uint16_t> dist_data;
    for (size_t j = 0; j + 1 < dist_bytes.size(); j += 2)
      dist_data.push_back(static_cast<uint16_t>(
          (dist_bytes[j] << 8) | dist_bytes[j + 1]));
    current_addr += dist_regs;
    data.emplace(static_cast<TactileSensorId>(i),
                 ParseTactileRegion(regs.data(), static_cast<int>(i), dist_data,
                                    region.sensor_count));
  }

  return data;
}

// Callbacks

void CANFDComm::SetJointsCallback(JointsCallback cb) {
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

void CANFDComm::SetHandDataCallback(HandStateCallback cb) {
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

void CANFDComm::SetTactileDataCallback(TactileDataCallback cb) {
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

FirmwareUpdateError CANFDComm::BootUpdate(const std::string& filename,
                                          std::function<void(int)> progress) {
  (void)filename;
  (void)progress;
  GHAND_LOG_WARNING("BootUpdate not supported on CANFD");
  return FirmwareUpdateError::NOT_SUPPORTED;
}

bool CANFDComm::QueryFirmwareUpdateResults(FirmwareUpdateResults* results) {
  (void)results;
  return false;
}

// Polling subscription

void CANFDComm::EnsurePollStarted() {
  if (!poll_thread_.joinable()) {
    poll_stop_.store(false);
    poll_thread_ = std::thread(&CANFDComm::PollLoop, this);
  }
}

void CANFDComm::StopPoll() {
  poll_stop_.store(true);
  if (poll_thread_.joinable()) {
    poll_thread_.join();
  }
}

void CANFDComm::PollLoop() {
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
          InvokeCallback("CANFD", "hand-state", state, slave,
                         valid ? &feedback.hand : nullptr,
                         state_read ? &machine : nullptr);
        }
        if (!read_feedback) continue;
        if (joints && !config_.valid_joints.empty()) {
          feedback.joints = GetJoints(slave);
          if (!feedback.joints.empty()) {
            InvokeCallback("CANFD", "joints", joints, slave, feedback.joints);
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
            InvokeCallback("CANFD", "tactile", tactile, slave, feedback.tactile);
          }
        }
      }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

SdkError CANFDComm::GetHandStateMachine(uint16_t slave,
                                        HandRuntimeState* state) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).empty() || state == nullptr)
    return SdkError::INVALID_ARGUMENT;
  std::vector<uint8_t> bytes;
  const SdkError error =
      ReadInputBytes(slave, protocol::kHandRuntimeStateRegister, 1, &bytes);
  if (error != SdkError::OK) return error;
  if (bytes.size() < 2) return SdkError::PROTOCOL_ERROR;
  *state = static_cast<HandRuntimeState>(bytes[1]);
  return SdkError::OK;
}

std::vector<ConnectedHand> CANFDComm::GetConnectedHands() {
  std::lock_guard<std::mutex> lock(hands_mutex_);
  std::vector<ConnectedHand> result;
  for (const auto& hand : hands_) result.push_back(hand.second);
  return result;
}
std::vector<uint16_t> CANFDComm::TargetSlaves(uint16_t slave) {
  std::lock_guard<std::mutex> lock(hands_mutex_);
  std::vector<uint16_t> result;
  for (const auto& hand : hands_)
    if (slave == 0 || slave == hand.first) result.push_back(hand.first);
  return result;
}

}  // namespace internal
}  // namespace ghand
