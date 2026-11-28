// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#ifndef SRC_COMM_ICOMM_H_
#define SRC_COMM_ICOMM_H_

#include <chrono>
#include <thread>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "ghand/types.h"
#include "product_config.h"
#include "protocol_constants.h"

namespace ghand {
namespace internal {

using JointsCallback =
    std::function<void(std::uint16_t slave, const std::vector<JointData>&)>;
// Null feedback reports only the runtime state. A null state means unknown.
using HandStateCallback = std::function<void(
    std::uint16_t slave, const HandData*, const HandRuntimeState*)>;
using TactileDataCallback = std::function<void(
    std::uint16_t slave, const std::map<TactileSensorId, TactileData>&)>;

// One hand found on the bus. Internal: the public API exposes hands as GHand
// objects instead.
struct ConnectedHand {
  // Transport-specific hand identifier: an EtherCAT slave index starting from
  // 1, or the RS485/CANFD slave address (e.g. 0x31).
  uint16_t slave_index = 0;
  HandType hand_type = HandType::NONE;
  DeviceInfo device_info;
};

constexpr bool IsFinalFirmwareResult(FirmwareResult result) {
  return result == FirmwareResult::kSuccess ||
         result == FirmwareResult::kFailed ||
         result == FirmwareResult::kNoResult ||
         result == FirmwareResult::kNotNeeded;
}

struct FirmwareUpdateResults {
  FirmwareResult main = FirmwareResult::kPending;
  FirmwareResult position_sensor = FirmwareResult::kPending;
  FirmwareResult tactile_board = FirmwareResult::kPending;
  FirmwareResult motor_driver = FirmwareResult::kPending;
  FirmwareResult thumb_tactile = FirmwareResult::kPending;
  FirmwareResult finger_tactile = FirmwareResult::kPending;
};

/**
 * @brief Communication abstraction interface
 *
 * Provides a unified business-level communication interface for
 * EtherCAT/CANFD/RS485.
 * Implementations handle underlying protocol differences and provide
 * standardized device operations to upper layers.
 */
class IComm {
 public:
  virtual ~IComm() = default;

  // Connection management
  virtual int Connect(const std::string& device_name, uint8_t slave_id,
                      uint8_t baudrate_gear) = 0;
  virtual int Disconnect() = 0;
  virtual bool IsConnected() const = 0;
  virtual std::map<std::string, std::string> SearchAdapters() = 0;
  virtual void UpdateConfig(const ProductConfig& config) = 0;
  virtual SdkError SetSlaveId(uint16_t slave_index, uint8_t new_slave_id) = 0;
  virtual SdkError SetBaudrateConfig(uint16_t slave_index,
                                     uint8_t baudrate_gear) = 0;
  // Device info
  virtual DeviceInfo GetDeviceInfo(uint16_t slave_index) = 0;
  virtual HandType GetHandType(uint16_t slave_index) = 0;

  // Hand enumeration. slave_index is transport-specific: an EtherCAT slave
  // index starting from 1, or the RS485/CANFD slave address (e.g. 0x31).
  virtual std::vector<ConnectedHand> GetConnectedHands() = 0;

  // slave_index == 0 acts on every enumerated hand using individually
  // addressed operations. Reads require one nonzero hand identifier.
  // Command methods report OK on success, or the classified failure:
  // NOT_CONNECTED, INVALID_ARGUMENT, NOT_SUPPORTED, TIMEOUT,
  // TRANSPORT_ERROR, PROTOCOL_ERROR, CONFIG_ERROR or DEVICE_REJECTED.
  virtual SdkError MoveJoints(uint16_t slave_index,
                              const std::vector<JointCommand>& joints,
                              HandControlMode mode) = 0;
  virtual SdkError Stop(uint16_t slave_index) = 0;

  virtual SdkError DisableHand(uint16_t) {
    return SdkError::NOT_SUPPORTED;
  }

  virtual SdkError GetHandStateMachine(uint16_t, HandRuntimeState*) {
    return SdkError::NOT_SUPPORTED;
  }

  virtual SdkError GetStallTolerances(uint16_t, std::map<JointId, uint8_t>*) {
    return SdkError::NOT_SUPPORTED;
  }

  virtual SdkError SetStallTolerances(uint16_t,
                                     const std::map<JointId, uint8_t>&) {
    return SdkError::NOT_SUPPORTED;
  }

  virtual SdkError GetPidParameters(uint16_t, std::vector<uint16_t>*) {
    return SdkError::NOT_SUPPORTED;
  }

  virtual SdkError SetPidParameters(uint16_t, const std::vector<uint16_t>&) {
    return SdkError::NOT_SUPPORTED;
  }

  // System operations
  virtual SdkError ClearFault(uint16_t slave_index) = 0;

  // Tactile sensor
  virtual SdkError OpenTactile(uint16_t slave_index) = 0;
  virtual SdkError CloseTactile(uint16_t slave_index) = 0;
  virtual SdkError ZeroTactile(uint16_t slave_index) = 0;

  // Data callbacks
  virtual void SetJointsCallback(JointsCallback cb) = 0;
  virtual void SetHandDataCallback(HandStateCallback cb) = 0;
  virtual void SetTactileDataCallback(TactileDataCallback cb) = 0;

  // Firmware update
  virtual FirmwareUpdateError BootUpdate(const std::string& filename,
                                         std::function<void(int)> progress) = 0;
  virtual bool QueryFirmwareUpdateResults(FirmwareUpdateResults* results) = 0;

 protected:
  // Shared device workflows, independent of wire encoding.
  // A terminal non-success mailbox value is a device rejection; never reaching
  // a terminal value means the status could not be read in time.
  static SdkError WaitCommandMailbox(
      const std::function<bool(uint16_t*)>& read, int baseline = -1,
      int timeout_ms = protocol::kCommandTimeoutMs) {
    auto start = std::chrono::steady_clock::now();
    bool busy_seen = false;
    while (std::chrono::steady_clock::now() - start <
           std::chrono::milliseconds(timeout_ms)) {
      uint16_t value = 0;
      if (read(&value)) {
        if (value == protocol::kMailboxBusy) busy_seen = true;
        const bool terminal = value == protocol::kMailboxSuccess ||
                              value == protocol::kMailboxRejectionCode2 ||
                              value == protocol::kMailboxRejectionCode3;
        if (terminal && (busy_seen || value != baseline ||
                         std::chrono::steady_clock::now() - start >=
                             std::chrono::milliseconds(
                                 protocol::kUnchangedMailboxGracePeriodMs))) {
          return value == protocol::kMailboxSuccess ? SdkError::OK
                                                    : SdkError::DEVICE_REJECTED;
        }
      }
      std::this_thread::sleep_for(
          std::chrono::milliseconds(protocol::kCommandPollIntervalMs));
    }
    return SdkError::TIMEOUT;
  }

  static bool WaitConnectionState(const std::function<bool(uint16_t*)>& read) {
    auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(protocol::kConnectionTimeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
      uint16_t value = 0;
      if (read(&value)) {
        const uint16_t state = value & protocol::kConnectionStateMask;
        if (state == protocol::kConnectionReady) return true;
        if (state == protocol::kConnectionRejected) return false;
      }
      std::this_thread::sleep_for(
          std::chrono::milliseconds(protocol::kConnectionPollIntervalMs));
    }
    return false;
  }
};

}  // namespace internal
}  // namespace ghand

#endif  // SRC_COMM_ICOMM_H_
