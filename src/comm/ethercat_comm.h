// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#ifndef SRC_COMM_ETHERCAT_COMM_H_
#define SRC_COMM_ETHERCAT_COMM_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "file_lock.h"
#include "icomm.h"
#include "product_config.h"
#include "register_codec.h"

namespace ghand {
namespace internal {

// EtherCAT RPDO uses its own little-endian layout and omitted-joint policy.
inline std::vector<uint8_t> EncodeEthercatCommand(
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

constexpr size_t kFirmwareBufferSize = 8 * 1024 * 1024;

class EtherCATComm : public IComm {
 public:
  explicit EtherCATComm(const ProductConfig& config);
  ~EtherCATComm() override;

  EtherCATComm(const EtherCATComm&) = delete;
  EtherCATComm& operator=(const EtherCATComm&) = delete;
  EtherCATComm(EtherCATComm&&) = delete;
  EtherCATComm& operator=(EtherCATComm&&) = delete;

  // IComm interface implementation
  int Connect(const std::string& device_name, uint8_t slave_id,
              uint8_t baudrate_gear) override;
  int Disconnect() override;
  bool IsConnected() const override { return is_connected_; }
  std::map<std::string, std::string> SearchAdapters() override;
  void UpdateConfig(const ProductConfig& config) override;
  SdkError SetSlaveId(uint16_t slave, uint8_t slave_id) override;
  SdkError SetBaudrateConfig(uint16_t slave, uint8_t baudrate_gear) override;
  std::vector<ConnectedHand> GetConnectedHands() override;

  DeviceInfo GetDeviceInfo(uint16_t slave) override;
  HandType GetHandType(uint16_t slave) override;

  SdkError MoveJoints(uint16_t slave, const std::vector<JointCommand>& joints,
                      HandControlMode mode) override;
  SdkError Stop(uint16_t slave) override;
  SdkError DisableHand(uint16_t slave) override;
  SdkError GetHandStateMachine(uint16_t slave,
                               HandRuntimeState* state) override;
  SdkError GetStallTolerances(uint16_t slave,
                              std::map<JointId, uint8_t>* values) override;
  SdkError SetStallTolerances(
      uint16_t slave, const std::map<JointId, uint8_t>& values) override;
  SdkError GetPidParameters(uint16_t slave,
                            std::vector<uint16_t>* values) override;
  SdkError SetPidParameters(uint16_t slave,
                            const std::vector<uint16_t>& values) override;

  SdkError ClearFault(uint16_t slave) override;

  SdkError OpenTactile(uint16_t slave) override;
  SdkError CloseTactile(uint16_t slave) override;
  SdkError ZeroTactile(uint16_t slave) override;

  void SetJointsCallback(JointsCallback cb) override;
  void SetHandDataCallback(HandStateCallback cb) override;
  void SetTactileDataCallback(TactileDataCallback cb) override;

  FirmwareUpdateError BootUpdate(const std::string& filename,
                                 std::function<void(int)> progress) override;
  bool QueryFirmwareUpdateResults(FirmwareUpdateResults* results) override;

  // Low-level EtherCAT API (retained for internal use)
  int SDORead(std::uint16_t slave, std::uint16_t index, std::uint8_t subindex,
              int* size, void* data, int timeout);

  int SDOWrite(std::uint16_t slave, std::uint16_t index, std::uint8_t subindex,
               int size, void* data, int timeout);

  SdkError SendRxPDO(uint16_t slave_id, uint16_t pdo_index,
                     uint32_t data_size, uint8_t* data);

  uint8_t* ReadTxPDO(uint16_t slave);

 private:
  friend struct ProtocolTestAccess;
  struct SoemState;

  // Instance state
  std::unique_ptr<SoemState> soem_;
  std::atomic<bool> stop_threads_{true};
  std::atomic<bool> firmware_reset_pending_{false};

  int expectedWKC_ = 0;
  // Guarded by rt_context_mutex_ while the threads are running.
  int wkc_ = 0;
  int mappingdone_ = 0;
  std::atomic<int> dorun_{0};
  std::atomic<int> inOP_{0};
  std::atomic<bool> is_connected_{false};
  std::atomic<int> dowkccheck_{0};
  int currentgroup_ = 0;
  int cycle_ = 0;
  int64_t cycletime_ = 10000000;

  uint8_t rxpdo_buffer_[2 + 12 * static_cast<size_t>(JointId::NUM_JOINTS)] = {
      0};
  size_t rxpdo_size_ = 0;

  std::mutex context_mutex_;
  // Serializes SDO transactions and mailbox mode changes. The PDO thread
  // must be able to service the mailbox while an SDO caller holds this lock.
  std::mutex mailbox_mutex_;
  std::mutex rt_context_mutex_;
  FileLock device_lock_;

  std::function<void(int)> state_update_callback_;

  uint8_t file_buffer_[kFirmwareBufferSize] = {0};

  // Callbacks
  JointsCallback joints_callback_;
  HandStateCallback hand_state_callback_;
  TactileDataCallback tactile_callback_;
  // Protects callback registration/copy only.
  // Never hold this mutex while invoking user callbacks.
  mutable std::mutex callback_mutex_;

  ProductConfig config_;
  std::map<uint16_t, std::map<JointId, JointCommand>> joint_commands_;
  std::map<uint16_t, HandControlMode> hand_modes_;
  std::vector<ConnectedHand> hands_;
  std::vector<uint16_t> TargetSlaves(uint16_t slave);
  std::vector<std::vector<uint8_t>> rxpdo_buffers_;
  std::vector<size_t> rxpdo_sizes_;
  std::mutex command_mutex_;
  SdkError ExecuteSdoCommand(uint16_t slave, uint16_t index, uint8_t command,
                             uint8_t command_subindex = 1,
                             uint8_t state_subindex = 2,
                             uint8_t result_subindex = 3);
  SdkError WriteSdoParameters(uint16_t slave, uint16_t index,
                              const std::vector<uint8_t>& bytes);

  // SOEM's FoE hook does not receive an instance or context.
  static EtherCATComm* foe_instance_;
  std::function<void(int)> progress_callback_;
  int32_t foe_last_packet_ = -1;
  void LogSoemErrors(const char* phase);

  // Methods
  void CloseContext();
  void ResetContext();
  bool InputBin(const char* fname, int* length);

  bool StartThreads();
  void StopThreads();

  void Ecatthread();
  void Ecatcheck();

  // Firmware version helper
  std::string ReadFirmwareVersion(uint16_t slave, uint8_t mcu_id);
  FirmwareUpdateError CompleteFirmwareResetHandshake(uint16_t slave);

  // Static helper methods
  static int FoeProgressHook(uint16_t slave, int packetnumber, int totalsize);

  // Parse PDO raw data and trigger structured callbacks
  void ParseHandAndJoints(const uint8_t* data, size_t size, size_t* offset,
                          std::vector<JointData>* parsed_joints,
                          HandData* parsed_temperature) const;
  std::map<TactileSensorId, TactileData> ParseTactileData(
      const uint8_t* data, size_t size, size_t* offset) const;
  void ParseAndNotify(const uint8_t* data, size_t size, uint16_t slave,
                      const HandRuntimeState* machine);
};

}  // namespace internal
}  // namespace ghand

#endif  // SRC_COMM_ETHERCAT_COMM_H_
