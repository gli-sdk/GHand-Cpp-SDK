// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#define _USE_MATH_DEFINES
#include "ghand_impl.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "canfd_comm.h"
#include "ethercat_comm.h"
#include "ghand/logging.h"
#include "ghand_callback_manager.h"
#include "logging_macros.h"
#include "product_config_loader.h"
#include "rs485_comm.h"

namespace {

bool IsVersionNewer(const std::string& old_ver, const std::string& new_ver) {
  auto parse = [](const std::string& ver) {
    std::vector<int> parts;
    std::stringstream ss(ver);
    std::string part;
    while (std::getline(ss, part, '.')) {
      errno = 0;
      char* end = nullptr;
      long value = std::strtol(part.c_str(), &end, 10);
      if (end == part.c_str() || errno == ERANGE ||
          value < std::numeric_limits<int>::min() ||
          value > std::numeric_limits<int>::max()) {
        parts.push_back(0);
      } else {
        parts.push_back(static_cast<int>(value));
      }
    }
    return parts;
  };
  auto old_parts = parse(old_ver);
  auto new_parts = parse(new_ver);
  for (size_t i = 0; i < (std::max)(old_parts.size(), new_parts.size()); ++i) {
    int old_v = i < old_parts.size() ? old_parts[i] : 0;
    int new_v = i < new_parts.size() ? new_parts[i] : 0;
    if (new_v > old_v) return true;
    if (new_v < old_v) return false;
  }
  return false;
}

ghand::FirmwareUpdateError CheckFirmwareUpdateResults(
    const ghand::internal::FirmwareUpdateResults& results, bool lite1) {
  using ghand::FirmwareResult;
  using ghand::FirmwareUpdateError;
  struct McuResult {
    FirmwareResult value;
    FirmwareUpdateError failure;
    bool supported_on_lite1;
  };
  const McuResult mcus[] = {
      {results.main, FirmwareUpdateError::MAIN_CONTROLLER_FAILED, true},
      {results.position_sensor, FirmwareUpdateError::POSITION_SENSOR_FAILED,
       false},
      {results.tactile_board, FirmwareUpdateError::TACTILE_SENSOR_FAILED, true},
      {results.motor_driver, FirmwareUpdateError::MOTOR_DRIVER_FAILED, true},
      {results.thumb_tactile, FirmwareUpdateError::TACTILE_SENSOR_FAILED, false},
      {results.finger_tactile, FirmwareUpdateError::TACTILE_SENSOR_FAILED, false},
  };

  // Query errors take precedence over no-result reports and MCU failures.
  bool no_upgrade_result = false;
  auto first_failure = FirmwareUpdateError::SUCCESS;
  for (const auto& mcu : mcus) {
    if (lite1 && !mcu.supported_on_lite1) continue;
    if (!ghand::internal::IsFinalFirmwareResult(mcu.value))
      return FirmwareUpdateError::QUERY_FAILED;
    if (mcu.value == FirmwareResult::kNoResult) {
      no_upgrade_result = true;
    } else if (mcu.value == FirmwareResult::kFailed &&
               first_failure == FirmwareUpdateError::SUCCESS) {
      first_failure = mcu.failure;
    }
  }
  return no_upgrade_result ? FirmwareUpdateError::NO_UPGRADE_RESULT
                           : first_failure;
}

}  // anonymous namespace

namespace ghand {
namespace internal {

GHandImpl::GHandImpl(ProductType product_type, CommType comm_type)
    : comm_type_(comm_type), device_name_("") {
  config_ = LoadProductConfig(product_type);
  if (config_.name.empty()) {
    GHAND_LOG_ERROR("Failed to load product config for product type: "
                    << ToString(product_type));
    return;
  }

  switch (comm_type) {
    case CommType::ETHERCAT:
      comm_ = std::unique_ptr<EtherCATComm>(new EtherCATComm(config_));
      break;
    case CommType::CANFD:
      comm_ = std::unique_ptr<CANFDComm>(new CANFDComm(config_));
      break;
    case CommType::RS485:
      comm_ = std::unique_ptr<RS485Comm>(new RS485Comm(config_));
      break;
    default:
      GHAND_LOG_WARNING("Unsupported communication type");
      break;
  }
  callback_manager_ =
      std::unique_ptr<GHandCallbackManager>(new GHandCallbackManager());
  SetupCallbacks();
}

GHandImpl::~GHandImpl() {
  if (comm_) comm_->Disconnect();
}

void GHandImpl::SetupCallbacks() {
  comm_->SetJointsCallback(
      [this](uint16_t slave, const std::vector<JointData>& joints) {
        callback_manager_->UpdateJoints(slave, joints);
      });
  comm_->SetHandStateCallback(
      [this](uint16_t slave, const HandData* state,
             const HandRuntimeState* machine) {
        callback_manager_->UpdateTemperature(slave, state, machine);
      });
  comm_->SetTactileDataCallback(
      [this](uint16_t slave,
             const std::map<TactileSensorId, TactileData>& data) {
        callback_manager_->UpdateTactileData(slave, data);
      });
}

ResultOf<std::vector<ConnectedHand>> GHandImpl::ConnectToDevice(
    const std::string& device_name, uint8_t slave_id, uint8_t baudrate_gear) {
  comm_->Disconnect();
  callback_manager_->Clear();
  device_info_ = DeviceInfo();
  int result = comm_->Connect(device_name, slave_id, baudrate_gear);
  if (result == 0) {
    device_name_ = device_name;
    GHAND_LOG_INFO("comm=" << ToString(comm_type_)
                           << " result=ok device=" << device_name);

    const std::vector<ConnectedHand> hands = comm_->GetConnectedHands();
    if (hands.empty()) {
      comm_->Disconnect();
      return {SdkError::DEVICE_REJECTED,
              "no controllable hand found on the bus"};
    }

    // Verify the reported device name against the selected product.
    device_info_ = hands.front().device_info;
    std::string dev_name = device_info_.device_name;
    if (!dev_name.empty()) {
      if (!config_.name.empty()) {
        std::vector<std::string> config_names = config_.aliases;
        config_names.push_back(config_.name);
        bool name_matched = false;
        for (const auto& name : config_names) {
          std::string dev_lower = dev_name;
          std::string cfg_lower = name;
          const auto to_lower = [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
          };
          std::transform(dev_lower.begin(), dev_lower.end(), dev_lower.begin(),
                         to_lower);
          std::transform(cfg_lower.begin(), cfg_lower.end(), cfg_lower.begin(),
                         to_lower);
          if (dev_lower == cfg_lower) {
            name_matched = true;
            break;
          }
        }
        if (!name_matched) {
          GHAND_LOG_ERROR("Device name mismatch: device reports \""
                          << dev_name << "\", config expects \"" << config_.name
                          << "\"");
          comm_->Disconnect();
          return {SdkError::PRODUCT_MISMATCH,
                  "device name mismatch: " + dev_name};
        }
      }
    }
    for (const auto& hand : hands) {
      ProductConfig actual = FindConfigByName(hand.device_info.device_name);
      if (actual.model.empty() || actual.model != config_.model) {
        device_info_ = hand.device_info;
        comm_->Disconnect();
        return {SdkError::PRODUCT_MISMATCH,
                "all hands on one Master must use the same product profile: " +
                    hand.device_info.device_name};
      }
    }
    GHAND_LOG_INFO("op=connect comm=" << ToString(comm_type_)
                                      << " result=ok device_name="
                                      << device_name_);
    return hands;
  }
  if (comm_type_ == CommType::CANFD) {
    if (result == CANFDDriver::kConfigAckTimeout) {
      return {SdkError::TIMEOUT, "CANFD adapter configuration ACK timed out"};
    }
    if (result == CANFDDriver::kInvalidConfigAck) {
      return {SdkError::PROTOCOL_ERROR, "invalid CANFD adapter configuration ACK"};
    }
  }
  GHAND_LOG_ERROR("op=connect comm=" << ToString(comm_type_)
                                     << " result=transport_error code="
                                     << result);
  return {SdkError::TRANSPORT_ERROR,
          "connect failed with transport result " + std::to_string(result)};
}

ResultOf<std::vector<ConnectedHand>> GHandImpl::AutoConnect(
    uint8_t slave_id, uint8_t baudrate_gear) {
  device_info_ = DeviceInfo();
  ResultOf<std::vector<ConnectedHand>> mismatch_result;
  DeviceInfo mismatch_info;
  std::string mismatch_device;
  std::map<std::string, std::string> adapter_names = SearchAdapters();
  if (adapter_names.empty()) {
    return {SdkError::NOT_CONNECTED, "no communication adapters found"};
  }
  ResultOf<std::vector<ConnectedHand>> result{
      SdkError::TRANSPORT_ERROR, "no adapter carries a controllable hand"};
  for (const auto& adapter_pair : adapter_names) {
    result = ConnectToDevice(adapter_pair.first, slave_id, baudrate_gear);
    if (result) return result;
    if (result.code == SdkError::PRODUCT_MISMATCH &&
        mismatch_result.code != SdkError::PRODUCT_MISMATCH) {
      mismatch_result = result;
      mismatch_info = device_info_;
      mismatch_device = adapter_pair.first;
    }
  }
  if (mismatch_result.code == SdkError::PRODUCT_MISMATCH) {
    device_info_ = mismatch_info;
    device_name_ = mismatch_device;
    return mismatch_result;
  }
  return result;
}

ResultOf<std::vector<ConnectedHand>> GHandImpl::Connect(
    const std::string& device_name, uint8_t slave_id) {
  const uint8_t baudrate_gear =
      comm_type_ == CommType::CANFD
          ? static_cast<uint8_t>(CANFDBitTiming::TIMING_1M_5M)
          : static_cast<uint8_t>(RS485BaudRate::RATE_1000000);
  return Connect(device_name, slave_id, baudrate_gear);
}

ResultOf<std::vector<ConnectedHand>> GHandImpl::Connect(
    const std::string& device_name, uint8_t slave_id, uint8_t baudrate_gear) {
  if (device_name == "auto") {
    return AutoConnect(slave_id, baudrate_gear);
  }
  return ConnectToDevice(device_name, slave_id, baudrate_gear);
}

ResultOf<std::vector<ConnectedHand>> GHandImpl::Connect(
    const std::string& device_name, uint8_t slave_id, RS485BaudRate baud_rate) {
  if (comm_type_ != CommType::RS485) {
    device_info_ = DeviceInfo();
    GHAND_LOG_ERROR("RS485BaudRate requires RS485 communication");
    return {SdkError::INVALID_ARGUMENT,
            "RS485BaudRate requires RS485 communication"};
  }
  return Connect(device_name, slave_id, static_cast<uint8_t>(baud_rate));
}

ResultOf<std::vector<ConnectedHand>> GHandImpl::Connect(
    const std::string& device_name, uint8_t slave_id, CANFDBitTiming timing) {
  if (comm_type_ != CommType::CANFD) {
    device_info_ = DeviceInfo();
    GHAND_LOG_ERROR("CANFDBitTiming requires CANFD communication");
    return {SdkError::INVALID_ARGUMENT,
            "CANFDBitTiming requires CANFD communication"};
  }
  return Connect(device_name, slave_id, static_cast<uint8_t>(timing));
}

Result GHandImpl::Disconnect() {
  GHAND_LOG_INFO("op=disconnect comm=" << ToString(comm_type_));

  // A master can exist without a backend: the constructor returns early when
  // the product config is missing, and an unknown CommType builds none. Master
  // calls Disconnect() from its destructor even for such an object, which is
  // exactly the object Master::Create() reports as unusable, so both members
  // have to be optional here.
  if (!comm_) return {};

  int result = comm_->Disconnect();
  if (callback_manager_) callback_manager_->Clear();

  if (result == 0) {
    GHAND_LOG_INFO("op=disconnect comm=" << ToString(comm_type_)
                                         << " result=ok");
    return {};
  }
  GHAND_LOG_ERROR("op=disconnect comm=" << ToString(comm_type_)
                                        << " result=transport_error");
  return {SdkError::TRANSPORT_ERROR, "disconnect failed"};
}

bool GHandImpl::IsConnected() const { return comm_->IsConnected(); }

Result GHandImpl::SetSlaveId(uint16_t slave_index, uint8_t new_slave_id) {
  if (!IsConnected()) {
    GHAND_LOG_ERROR("Cannot set slave ID: device not connected");
    return {SdkError::NOT_CONNECTED, "device is not connected"};
  }
  const SdkError error = comm_->SetSlaveId(slave_index, new_slave_id);
  if (error != SdkError::OK) {
    return {error, "slave ID change failed"};
  }
  callback_manager_->RenameHand(slave_index, new_slave_id);
  return {};
}

Result GHandImpl::SetBaudrateConfig(uint16_t slave_index,
                                    RS485BaudRate baud_rate) {
  if (comm_type_ != CommType::RS485) {
    GHAND_LOG_ERROR("RS485BaudRate requires RS485 communication");
    return {SdkError::INVALID_ARGUMENT,
            "RS485BaudRate requires RS485 communication"};
  }
  if (!IsConnected()) {
    GHAND_LOG_ERROR("Cannot set baudrate config: device not connected");
    return {SdkError::NOT_CONNECTED, "device is not connected"};
  }
  const SdkError error =
      comm_->SetBaudrateConfig(slave_index, static_cast<uint8_t>(baud_rate));
  if (error != SdkError::OK) {
    return {error, "baudrate configuration failed"};
  }
  return {};
}

Result GHandImpl::SetBaudrateConfig(uint16_t slave_index,
                                    CANFDBitTiming timing) {
  if (comm_type_ != CommType::CANFD) {
    GHAND_LOG_ERROR("CANFDBitTiming requires CANFD communication");
    return {SdkError::INVALID_ARGUMENT,
            "CANFDBitTiming requires CANFD communication"};
  }
  if (!IsConnected()) {
    GHAND_LOG_ERROR("Cannot set baudrate config: device not connected");
    return {SdkError::NOT_CONNECTED, "device is not connected"};
  }
  const SdkError error =
      comm_->SetBaudrateConfig(slave_index, static_cast<uint8_t>(timing));
  if (error != SdkError::OK) {
    return {error, "baudrate configuration failed"};
  }
  return {};
}

std::map<std::string, std::string> GHandImpl::SearchAdapters() const {
  auto adapters = comm_->SearchAdapters();
  for (const auto& adapter : adapters) {
    GHAND_LOG_DEBUG("Found adapter: " << adapter.first);
  }
  return adapters;
}

ResultOf<HandType> GHandImpl::GetHandType(uint16_t slave_index) const {
  if (slave_index == 0) {
    return {SdkError::INVALID_ARGUMENT,
            "a read names exactly one hand: slave_index 0 is invalid"};
  }
  return ResultOf<HandType>(comm_->GetHandType(slave_index));
}

ResultOf<DeviceInfo> GHandImpl::GetDeviceInfo(uint16_t slave_index) const {
  if (slave_index == 0) {
    return {SdkError::INVALID_ARGUMENT,
            "a read names exactly one hand: slave_index 0 is invalid"};
  }
  return ResultOf<DeviceInfo>(comm_->GetDeviceInfo(slave_index));
}

Result GHandImpl::MoveJoints(uint16_t slave_index,
                             const std::vector<JointCommand>& joints,
                             HandControlMode mode) {
  // Check device connection status
  if (!IsConnected()) {
    GHAND_LOG_ERROR("Cannot move joints: device not connected");
    return {SdkError::NOT_CONNECTED, "device is not connected"};
  }

  // Check if command is empty
  if (joints.empty()) {
    GHAND_LOG_WARNING("MoveJoints called with empty joint list");
    return {SdkError::INVALID_ARGUMENT, "joint command list is empty"};
  }

  if (config_.joint_command_format == JointCommandFormat::UNSPECIFIED)
    return {SdkError::NOT_SUPPORTED, "unknown product configuration"};
  if (!config_.supports_mit && mode == HandControlMode::MIT)
    return {SdkError::NOT_SUPPORTED, "Lite1 does not support MIT mode"};
  for (const auto& joint : joints) {
    if ((!config_.supports_mit &&
         joint.control_mode == JointControlMode::MIT) ||
        (!config_.supports_loop_type &&
         joint.loop_type != JointLoopType::CLOSED_LOOP) ||
        (config_.joint_command_format == JointCommandFormat::BASIC &&
         (joint.kp != 0 || joint.kd != 0)))
      return {SdkError::NOT_SUPPORTED,
              "Lite1 supports closed-loop position, velocity and current control without MIT gains"};
  }

  GHAND_LOG_DEBUG("Moving " << joints.size() << " joints");

  // Sort by valid_joints order, include only controllable joints from user
  // input.
  std::vector<JointCommand> ordered_joints;
  ordered_joints.reserve(joints.size());
  for (const auto& joint_id : config_.valid_joints) {
    if (config_.joint_limits.find(joint_id) == config_.joint_limits.end())
      continue;  // Skip read-only joints
    for (auto it = joints.rbegin(); it != joints.rend(); ++it) {
      const auto& joint = *it;
      if (joint.id == joint_id) {
        JointCommand limited = joint;
        uint8_t mode_value = static_cast<uint8_t>(limited.control_mode);
        if (mode_value > 3 || static_cast<uint8_t>(limited.loop_type) > 1 ||
            static_cast<uint8_t>(limited.control_state) > 2 ||
            (mode != HandControlMode::CUSTOM &&
             static_cast<uint8_t>(mode) > 3) ||
            !std::isfinite(limited.angle)) {
          return {SdkError::INVALID_ARGUMENT,
                  "invalid joint mode, state or angle"};
        }
        HandControlMode effective = mode;
        if (effective == HandControlMode::CUSTOM)
          effective = static_cast<HandControlMode>(mode_value & 0x0F);
        ClampJointAngle(limited);
        const int velocity = limited.velocity;
        const int current = limited.current;
        if (effective == HandControlMode::VELOCITY ||
            effective == HandControlMode::MIT) {
          limited.velocity =
              static_cast<int16_t>(std::max(-100, std::min(100, velocity)));
        } else if (effective != HandControlMode::CURRENT) {
          limited.velocity =
              static_cast<int16_t>(std::min(100, std::abs(velocity)));
        }
        if (effective == HandControlMode::CURRENT ||
            effective == HandControlMode::MIT) {
          limited.current =
              static_cast<int16_t>(std::max(-100, std::min(100, current)));
        } else {
          limited.current =
              static_cast<int16_t>(std::min(100, std::abs(current)));
        }
        if (effective == HandControlMode::MIT) {
          const int kp =
              std::max(0, std::min(32767, static_cast<int>(limited.kp)));
          const int kd =
              std::max(0, std::min(32767, static_cast<int>(limited.kd)));
          if (kp != limited.kp || kd != limited.kd) {
            GHAND_LOG_WARNING("[Joint] " << ToString(limited.id)
                                         << " MIT gains adjusted from kp="
                                         << limited.kp << ", kd=" << limited.kd
                                         << " to kp=" << kp << ", kd=" << kd);
          }
          limited.kp = static_cast<int16_t>(kp);
          limited.kd = static_cast<int16_t>(kd);
        }
        ordered_joints.push_back(limited);
        break;
      }
    }
  }

  if (ordered_joints.empty()) {
    return {SdkError::INVALID_ARGUMENT,
            "joint command list contains no controllable joints"};
  }

  const SdkError error = comm_->MoveJoints(slave_index, ordered_joints, mode);
  if (error != SdkError::OK)
    return {error, "move joints command failed"};
  return {};
}

Result GHandImpl::Stop(uint16_t slave_index) {
  if (!IsConnected())
    return {SdkError::NOT_CONNECTED, "device is not connected"};
  const SdkError error = comm_->Stop(slave_index);
  if (error != SdkError::OK) return {error, "stop command failed"};
  return {};
}

Result GHandImpl::ClearFault(uint16_t slave_index) {
  GHAND_LOG_INFO("op=clear_fault comm=" << ToString(comm_type_));
  const SdkError error = comm_->ClearFault(slave_index);
  GHAND_LOG_INFO("op=clear_fault comm=" << ToString(comm_type_) << " result="
                                        << ToString(error));
  if (error != SdkError::OK) return {error, "clear fault failed"};
  return {};
}

Result GHandImpl::OpenTactile(uint16_t slave_index) {
  const SdkError error = comm_->OpenTactile(slave_index);
  if (error != SdkError::OK) return {error, "open tactile failed"};
  return {};
}

Result GHandImpl::CloseTactile(uint16_t slave_index) {
  const SdkError error = comm_->CloseTactile(slave_index);
  if (error != SdkError::OK) return {error, "close tactile failed"};
  return {};
}

Result GHandImpl::ZeroTactile(uint16_t slave_index) {
  const SdkError error = comm_->ZeroTactile(slave_index);
  if (error != SdkError::OK) return {error, "zero tactile failed"};
  return {};
}

void GHandImpl::SetJointsCallback(
    uint16_t slave_index,
    std::function<void(const std::vector<JointData>& joints)> cb) {
  callback_manager_->SetJointsCallback(slave_index, cb);
}

void GHandImpl::SetHandStateCallback(
    uint16_t slave_index, std::function<void(const HandData& state)> cb) {
  callback_manager_->SetHandStateCallback(slave_index, cb);
}

void GHandImpl::SetTactileDataCallback(
    uint16_t slave_index,
    std::function<void(const std::map<TactileSensorId, TactileData>& data)>
        cb) {
  callback_manager_->SetTactileDataCallback(slave_index, cb);
}

ResultOf<HandData> GHandImpl::GetHandData(uint16_t slave_index) const {
  if (slave_index == 0) {
    return {SdkError::INVALID_ARGUMENT,
            "a read names exactly one hand: slave_index 0 is invalid"};
  }
  return ResultOf<HandData>(callback_manager_->GetHandData(slave_index));
}

ResultOf<std::vector<JointData>> GHandImpl::GetJointsData(
    uint16_t slave_index) const {
  if (slave_index == 0) {
    return {SdkError::INVALID_ARGUMENT,
            "a read names exactly one hand: slave_index 0 is invalid"};
  }
  return ResultOf<std::vector<JointData>>(
      callback_manager_->GetJointsData(slave_index));
}

ResultOf<std::map<TactileSensorId, TactileData>> GHandImpl::GetTactileData(
    uint16_t slave_index) const {
  if (slave_index == 0) {
    return {SdkError::INVALID_ARGUMENT,
            "a read names exactly one hand: slave_index 0 is invalid"};
  }
  return ResultOf<std::map<TactileSensorId, TactileData>>(
      callback_manager_->GetTactileData(slave_index));
}

FirmwareUpdateError GHandImpl::BootUpdate(
    uint16_t slave_index, const std::string& filename,
    std::function<void(int)> progress_callback) {
  if (comm_type_ != CommType::ETHERCAT) {
    return FirmwareUpdateError::NOT_SUPPORTED;
  }

  static std::atomic_flag update_in_progress = ATOMIC_FLAG_INIT;
  if (update_in_progress.test_and_set(std::memory_order_acquire)) {
    return FirmwareUpdateError::UPDATE_IN_PROGRESS;
  }
  struct ReleaseUpdateSlot {
    ~ReleaseUpdateSlot() {
      update_in_progress.clear(std::memory_order_release);
    }
  } release_update_slot;

  GHAND_LOG_INFO("Starting firmware update: " << filename);

  const int retry_count = 10;
  const int retry_delay_ms = 2000;
  const std::vector<ConnectedHand> hands = comm_->GetConnectedHands();
  if (hands.size() != 1 || slave_index != 1 ||
      hands.front().slave_index != slave_index) {
    return FirmwareUpdateError::NOT_SUPPORTED;
  }
  const uint16_t update_slave = slave_index;
  std::string last_version =
      comm_->GetDeviceInfo(update_slave).software_version;

  FirmwareUpdateError ret = comm_->BootUpdate(filename, progress_callback);
  if (ret == FirmwareUpdateError::SUCCESS) {
    for (int i = 0; i < retry_count; i++) {
      if (progress_callback) progress_callback(100);
      std::this_thread::sleep_for(std::chrono::milliseconds(retry_delay_ms));

      if (Connect(device_name_)) {
        FirmwareUpdateResults results;
        if (!comm_->QueryFirmwareUpdateResults(&results)) {
          return FirmwareUpdateError::QUERY_FAILED;
        }

        GHAND_LOG_INFO(
            "Firmware update results - main: "
            << static_cast<int>(results.main)
            << ", pos: " << static_cast<int>(results.position_sensor)
            << ", tactile_mcu: " << static_cast<int>(results.tactile_board)
            << ", motor: " << static_cast<int>(results.motor_driver)
            << ", thumb_tactile: " << static_cast<int>(results.thumb_tactile)
            << ", finger_tactile: "
            << static_cast<int>(results.finger_tactile));

        FirmwareUpdateError check = CheckFirmwareUpdateResults(
            results, config_.product_type == ProductType::GHandLite1);
        if (check != FirmwareUpdateError::SUCCESS) return check;

        if (!IsVersionNewer(
                last_version,
                comm_->GetDeviceInfo(update_slave).software_version)) {
          GHAND_LOG_WARNING("Firmware version not updated after upgrade");
          // GHAND_LOG_WARNING("Current version: " <<
          // comm_->GetDeviceInfo().software_version); GHAND_LOG_WARNING("Last
          // version: " << last_version);
        }

        return FirmwareUpdateError::SUCCESS;
      }
    }
    comm_->Disconnect();
    return FirmwareUpdateError::RECONNECT_FAILED;
  }
  if (comm_type_ == CommType::ETHERCAT &&
      (!comm_->IsConnected() ||
       ret == FirmwareUpdateError::FOE_TRANSFER_FAILED ||
       ret == FirmwareUpdateError::ENTER_BOOT_MODE_FAILED ||
       ret == FirmwareUpdateError::SWITCH_COMM_STATE_FAILED)) {
    comm_->Disconnect();
  }
  return ret;
}

void GHandImpl::ClampJointAngle(JointCommand& joint) {
  auto it = config_.joint_limits.find(joint.id);
  if (it == config_.joint_limits.end()) {
    return;  // No limit found (e.g., DIP joint)
  }

  const float min_angle = it->second.first;
  const float max_angle = it->second.second;
  if (joint.angle < min_angle) {
    GHAND_LOG_WARNING("[Joint] " << ToString(joint.id) << " angle "
                                 << joint.angle << " < min " << min_angle
                                 << ", set to " << min_angle);
    joint.angle = min_angle;
  } else if (joint.angle > max_angle) {
    GHAND_LOG_WARNING("[Joint] " << ToString(joint.id) << " angle "
                                 << joint.angle << " > max " << max_angle
                                 << ", set to " << max_angle);
    joint.angle = max_angle;
  }
}

Result GHandImpl::DisableHand(uint16_t slave_index) {
  if (!IsConnected())
    return {SdkError::NOT_CONNECTED, "device is not connected"};
  const SdkError error = comm_->DisableHand(slave_index);
  if (error != SdkError::OK) return {error, "disable hand failed"};
  return {};
}

ResultOf<HandRuntimeState> GHandImpl::GetHandStateMachine(
    uint16_t slave_index) {
  if (!IsConnected())
    return {SdkError::NOT_CONNECTED, "device is not connected"};
  if (slave_index == 0)
    return {SdkError::INVALID_ARGUMENT, "one hand must be selected"};
  HandRuntimeState value{};
  const SdkError error = comm_->GetHandStateMachine(slave_index, &value);
  if (error != SdkError::OK)
    return {error, "get hand state machine failed"};
  return value;
}

ResultOf<std::map<JointId, uint8_t>> GHandImpl::GetStallTolerances(
    uint16_t slave_index) {
  if (!IsConnected())
    return {SdkError::NOT_CONNECTED, "device is not connected"};
  if (config_.product_type == ProductType::GHandLite1)
    return {SdkError::NOT_SUPPORTED, "parameter access is not supported on Lite1"};
  if (slave_index == 0)
    return {SdkError::INVALID_ARGUMENT, "one hand must be selected"};
  if (comm_type_ != CommType::ETHERCAT)
    return {SdkError::NOT_SUPPORTED, "parameter access requires EtherCAT"};
  std::map<JointId, uint8_t> value{};
  const SdkError error = comm_->GetStallTolerances(slave_index, &value);
  if (error != SdkError::OK)
    return {error, "get stall tolerances failed"};
  return value;
}

Result GHandImpl::SetStallTolerances(uint16_t slave_index,
                                     const std::map<JointId, uint8_t>& values) {
  if (!IsConnected())
    return {SdkError::NOT_CONNECTED, "device is not connected"};
  if (config_.product_type == ProductType::GHandLite1)
    return {SdkError::NOT_SUPPORTED, "parameter access is not supported on Lite1"};
  if (slave_index == 0)
    return {SdkError::INVALID_ARGUMENT, "one hand must be selected"};
  if (comm_type_ != CommType::ETHERCAT)
    return {SdkError::NOT_SUPPORTED, "parameter access requires EtherCAT"};
  const SdkError error = comm_->SetStallTolerances(slave_index, values);
  if (error != SdkError::OK)
    return {error, "set stall tolerances failed"};
  return {};
}

ResultOf<std::vector<uint16_t>> GHandImpl::GetPidParameters(
    uint16_t slave_index) {
  if (!IsConnected())
    return {SdkError::NOT_CONNECTED, "device is not connected"};
  if (config_.product_type == ProductType::GHandLite1)
    return {SdkError::NOT_SUPPORTED, "parameter access is not supported on Lite1"};
  if (slave_index == 0)
    return {SdkError::INVALID_ARGUMENT, "one hand must be selected"};
  if (comm_type_ != CommType::ETHERCAT &&
      config_.product_type != ProductType::GHand5)
    return {SdkError::NOT_SUPPORTED,
            "parameter access requires GHand5 or EtherCAT"};
  std::vector<uint16_t> value{};
  const SdkError error = comm_->GetPidParameters(slave_index, &value);
  if (error != SdkError::OK)
    return {error, "get PID parameters failed"};
  return value;
}

Result GHandImpl::SetPidParameters(uint16_t slave_index,
                                   const std::vector<uint16_t>& values) {
  if (!IsConnected())
    return {SdkError::NOT_CONNECTED, "device is not connected"};
  if (config_.product_type == ProductType::GHandLite1)
    return {SdkError::NOT_SUPPORTED, "parameter access is not supported on Lite1"};
  if (slave_index == 0)
    return {SdkError::INVALID_ARGUMENT, "one hand must be selected"};
  if (comm_type_ != CommType::ETHERCAT &&
      config_.product_type != ProductType::GHand5)
    return {SdkError::NOT_SUPPORTED,
            "parameter access requires GHand5 or EtherCAT"};
  const SdkError error = comm_->SetPidParameters(slave_index, values);
  if (error != SdkError::OK)
    return {error, "set PID parameters failed"};
  return {};
}

}  // namespace internal
}  // namespace ghand
