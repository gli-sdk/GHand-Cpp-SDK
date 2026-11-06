// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#include "modbus_codec.h"

#include <chrono>
#include <thread>

namespace ghand {
namespace internal {

namespace {

constexpr float kAngleScale = 10.0f;

int16_t EncodeJointAngle(const JointCommand& joint) {
  return static_cast<int16_t>(joint.angle * kAngleScale);
}

}  // namespace

bool WaitCommandMailbox(const std::function<bool(uint16_t*)>& read,
                        int baseline, int timeout_ms) {
  auto start = std::chrono::steady_clock::now();
  bool busy_seen = false;
  while (std::chrono::steady_clock::now() - start <
         std::chrono::milliseconds(timeout_ms)) {
    uint16_t value = 0;
    if (read(&value)) {
      if (value == 0x0001) busy_seen = true;
      bool terminal = value == 0x0100 || value == 0x0200 || value == 0x0300;
      if (terminal && (busy_seen || value != baseline ||
                       std::chrono::steady_clock::now() - start >=
                           std::chrono::milliseconds(300))) {
        return value == 0x0100;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

bool WaitConnectionState(const std::function<bool(uint16_t*)>& read) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    uint16_t value = 0;
    if (read(&value)) {
      if ((value & 0xFF) == 1) return true;
      if ((value & 0xFF) == 3) return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return false;
}

std::vector<uint8_t> RegistersToBytes(const std::vector<uint16_t>& registers) {
  std::vector<uint8_t> bytes;
  bytes.reserve(registers.size() * 2);
  for (uint16_t reg : registers) {
    bytes.push_back(static_cast<uint8_t>((reg >> 8) & 0xFF));
    bytes.push_back(static_cast<uint8_t>(reg & 0xFF));
  }
  return bytes;
}

size_t JointCommandBytes(JointCommandFormat format) {
  switch (format) {
    case JointCommandFormat::WITH_GAINS:
      return 12;
    case JointCommandFormat::BASIC:
      return 8;
    default:
      return 0;
  }
}

size_t HandFeedbackBytes(const HandFeedbackFormat& format) {
  return 2 + format.warning_bytes + format.fault_bytes +
         format.critical_bytes + 2;
}

bool GetJointControlAddress(const ProductConfig& config, JointId joint,
                            uint16_t* address) {
  if (config.joint_command_format == JointCommandFormat::UNSPECIFIED || !address)
    return false;
  uint16_t next = static_cast<uint16_t>(config.mode_register + 1);
  for (JointId id : config.valid_joints) {
    if (!config.joint_limits.count(id)) continue;
    if (id == joint) {
      *address = next;
      return true;
    }
    next += static_cast<uint16_t>(
        JointCommandBytes(config.joint_command_format) / 2);
  }
  return false;
}

bool GetJointInputSpan(const ProductConfig& config, uint16_t* start_addr,
                       int* count) {
  if (config.joint_command_format == JointCommandFormat::UNSPECIFIED ||
      !start_addr || !count || config.valid_joints.empty())
    return false;
  *start_addr = static_cast<uint16_t>(
      kHandFeedbackRegister + HandFeedbackBytes(config.hand_feedback_format) / 2);
  *count = static_cast<int>(config.valid_joints.size() * 5);
  return true;
}

static std::string ParseUtf8String(const uint8_t* raw_bytes, size_t len) {
  std::string str(reinterpret_cast<const char*>(raw_bytes), len);
  // Strip null terminators and padding
  size_t end = str.find('\0');
  if (end != std::string::npos) {
    str.resize(end);
  }
  return str;
}

std::string ParseDeviceName(const uint8_t* raw_bytes, size_t len) {
  return ParseUtf8String(raw_bytes, len);
}

std::string ParseFirmwareVersion(const uint8_t* raw_bytes, size_t len) {
  return ParseUtf8String(raw_bytes, len);
}

std::string ParsePackedFirmwareVersion(uint16_t raw) {
  uint8_t version_high = static_cast<uint8_t>((raw >> 8) & 0xFF);
  uint8_t version_low = static_cast<uint8_t>(raw & 0xFF);
  uint8_t major = (version_high >> 5) & 0x07;
  uint8_t minor = version_high & 0x1F;
  uint8_t patch = (version_low >> 4) & 0x0F;
  return "V" + std::to_string(major) + "." + std::to_string(minor) + "." +
         std::to_string(patch);
}

uint32_t ParseSerialNumber(const uint8_t* raw_bytes, size_t len) {
  uint32_t serial = 0;
  for (size_t i = 0; i < len && i < 4; ++i) {
    serial = (serial << 8) | raw_bytes[i];
  }
  return serial;
}

std::string ParseAsciiSerialNumber(const uint8_t* raw_bytes, size_t len) {
  return ParseUtf8String(raw_bytes, len > 19 ? 19 : len);
}

uint8_t ParseHandType(const uint8_t* raw_bytes, size_t len) {
  if (len < 2) return 0;
  return raw_bytes[1];
}

HandData ParseHandInfo(const uint16_t* raw, size_t count,
                      const HandFeedbackFormat& format) {
  HandData hs{};
  if (!raw || count < HandFeedbackBytes(format) / 2) return hs;
  hs.joints_state = static_cast<HandControlState>(raw[0]);
  size_t offset = 2;
  auto copy_errors = [&](uint8_t* out, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i, ++offset)
      out[i] = static_cast<uint8_t>(raw[offset / 2] >> ((offset % 2) * 8));
  };
  copy_errors(hs.error_warn.data(), format.warning_bytes);
  copy_errors(hs.error_fault.data(), format.fault_bytes);
  copy_errors(hs.error_critical.data(), format.critical_bytes);
  hs.temperature = static_cast<int16_t>(raw[offset / 2]);
  return hs;
}

JointData ParseJointData(const uint16_t* raw, JointId joint_id) {
  JointData joint;
  joint.id = joint_id;

  uint8_t status_byte = raw[0] & 0xFF;
  uint8_t error_byte = (raw[0] >> 8) & 0xFF;
  joint.state = static_cast<JointState>(status_byte);
  joint.error = static_cast<JointErrorCode>(error_byte);
  joint.control_mode = static_cast<JointControlMode>(raw[1] & 0x0F);
  joint.loop_type = static_cast<JointLoopType>((raw[1] >> 4) & 0x0F);

  int16_t angle_raw = static_cast<int16_t>(raw[2]);
  joint.angle = angle_raw / 10.0f;

  int16_t velocity = static_cast<int16_t>(raw[3]);
  int16_t current = static_cast<int16_t>(raw[4]);
  joint.velocity = velocity;
  joint.current = current;

  return joint;
}

std::vector<JointData> ParseJoints(const uint16_t* raw, size_t count,
                                   const std::vector<JointId>& valid_joints) {
  std::vector<JointData> joints;
  joints.reserve(valid_joints.size());

  for (JointId joint_id : valid_joints) {
    size_t offset = static_cast<size_t>(joint_id) * 5;
    if (offset + 4 >= count) continue;
    joints.push_back(ParseJointData(raw + offset, joint_id));
  }
  return joints;
}

std::vector<JointData> ParseJoints(const uint16_t* raw, size_t count,
                                   const ProductConfig& config,
                                   uint16_t start_addr) {
  std::vector<JointData> joints;
  joints.reserve(config.valid_joints.size());
  uint16_t base = 0;
  int span = 0;
  if (!GetJointInputSpan(config, &base, &span)) return joints;
  for (size_t i = 0; i < config.valid_joints.size(); ++i) {
    const size_t address = base + i * 5;
    if (address < start_addr) continue;
    size_t offset = address - start_addr;
    if (offset + 4 >= count) continue;
    joints.push_back(ParseJointData(raw + offset, config.valid_joints[i]));
  }
  return joints;
}

std::pair<uint8_t, uint8_t> ParseTactileStateError(uint16_t first_reg) {
  return {static_cast<uint8_t>(first_reg & 0xFF),
          static_cast<uint8_t>(first_reg >> 8)};
}

std::vector<float> ParseTactileResultant(const uint16_t* raw,
                                         int region_index) {
  int base = 1 + region_index * 3;
  return {static_cast<int8_t>(raw[base] & 0xFF) / 10.0f,
          static_cast<int8_t>(raw[base + 1] & 0xFF) / 10.0f,
          (raw[base + 2] & 0xFF) / 10.0f};
}

std::vector<float> ParseTactileDistributed(const uint8_t* data_bytes,
                                           size_t byte_len, int count) {
  std::vector<float> forces;
  forces.reserve(count * 3);

  int expected_bytes = count * 3;
  size_t parse_len = (byte_len < static_cast<size_t>(expected_bytes))
                         ? byte_len
                         : static_cast<size_t>(expected_bytes);

  for (size_t i = 0; i + 2 < parse_len; i += 3) {
    int8_t fx_d = static_cast<int8_t>(data_bytes[i]);
    int8_t fy_d = static_cast<int8_t>(data_bytes[i + 1]);
    uint8_t fz_d = data_bytes[i + 2];
    forces.push_back(static_cast<float>(fx_d) / 10.0f);
    forces.push_back(static_cast<float>(fy_d) / 10.0f);
    forces.push_back(static_cast<float>(fz_d) / 10.0f);
  }
  return forces;
}

std::vector<uint16_t> EncodeJointCommand(const JointCommand& joint,
                                       const ProductConfig& config) {
  if (config.joint_command_format == JointCommandFormat::UNSPECIFIED) return {};
  int16_t angle_raw = EncodeJointAngle(joint);
  const uint8_t joint_mode =
      static_cast<uint8_t>(joint.control_mode) |
      (config.supports_loop_type ? static_cast<uint8_t>(joint.loop_type) << 4 : 0);
  const uint16_t mode_stop =
      (static_cast<uint16_t>(joint.control_state) << 8) | joint_mode;
  std::vector<uint16_t> words = {
      mode_stop,
      static_cast<uint16_t>(angle_raw),
      static_cast<uint16_t>(static_cast<int16_t>(joint.velocity)),
      static_cast<uint16_t>(static_cast<int16_t>(joint.current)),
  };
  if (config.joint_command_format == JointCommandFormat::WITH_GAINS) {
    words.push_back(static_cast<uint16_t>(joint.kp));
    words.push_back(static_cast<uint16_t>(joint.kd));
  }
  return words;
}

std::vector<uint16_t> EncodeHandCommand(
    const std::vector<JointCommand>& joints, HandControlMode mode,
    const ProductConfig& config,
    const std::map<JointId, HandControlMode>& modes) {
  if (config.joint_command_format == JointCommandFormat::UNSPECIFIED) return {};
  std::map<JointId, JointCommand> commands;
  for (const auto& joint : joints) commands[joint.id] = joint;
  std::vector<uint16_t> registers(1, 0x0100 | static_cast<uint8_t>(mode));
  for (JointId id : config.valid_joints) {
    if (!config.joint_limits.count(id)) continue;
    auto previous = modes.find(id);
    HandControlMode default_mode =
        previous == modes.end() ? HandControlMode::POSITION : previous->second;
    JointCommand joint;
    joint.id = id;
    joint.control_mode = static_cast<JointControlMode>(default_mode);
    joint.control_state = JointControlState::STOPPED;
    auto command = commands.find(id);
    if (command != commands.end()) joint = command->second;
    auto encoded = EncodeJointCommand(joint, config);
    registers.insert(registers.end(), encoded.begin(), encoded.end());
  }
  return registers;
}

std::vector<uint8_t> EncodeEthercatCommand(
    const ProductConfig& config, HandControlMode mode, bool enabled,
    const std::map<JointId, JointCommand>& commands) {
  if (config.joint_command_format == JointCommandFormat::UNSPECIFIED) return {};
  std::vector<uint8_t> bytes = {static_cast<uint8_t>(mode),
                                static_cast<uint8_t>(enabled)};
  for (JointId id : config.valid_joints) {
    if (!config.joint_limits.count(id)) continue;
    JointCommand joint;
    joint.control_state = JointControlState::DISABLED;
    auto it = commands.find(id);
    if (it != commands.end()) joint = it->second;
    auto encoded = EncodeJointCommand(joint, config);
    for (uint16_t word : encoded) {
      bytes.push_back(static_cast<uint8_t>(word));
      bytes.push_back(static_cast<uint8_t>(word >> 8));
    }
  }
  return bytes;
}

}  // namespace internal
}  // namespace ghand
