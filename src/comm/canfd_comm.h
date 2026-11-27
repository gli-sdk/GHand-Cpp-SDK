// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#ifndef SRC_COMM_CANFD_COMM_H_
#define SRC_COMM_CANFD_COMM_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "canfd_driver.h"
#include "icomm.h"
#include "product_config.h"

namespace ghand {
namespace internal {

/**
 * @brief CANFD communication implementation using Modbus-over-CANFD
 *
 * Implements the IComm interface, communicating with devices using Modbus
 * register access over CANFD frames (aligned with Python SDK behavior).
 */
class CANFDComm : public IComm {
 public:
  explicit CANFDComm(const ProductConfig& config);
  ~CANFDComm() override;

  CANFDComm(const CANFDComm&) = delete;
  CANFDComm& operator=(const CANFDComm&) = delete;
  CANFDComm(CANFDComm&&) = delete;
  CANFDComm& operator=(CANFDComm&&) = delete;

  // IComm interface implementation
  int Connect(const std::string& device_name, uint8_t slave_id,
              uint8_t baudrate_gear) override;
  int Disconnect() override;
  bool IsConnected() const override { return connected_.load(); }
  std::map<std::string, std::string> SearchAdapters() override;
  void UpdateConfig(const ProductConfig& config) override;
  SdkError SetSlaveId(uint16_t slave, uint8_t new_slave_id) override;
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
  SdkError GetPidParameters(uint16_t slave,
                            std::vector<uint16_t>* values) override;
  SdkError SetPidParameters(uint16_t slave,
                            const std::vector<uint16_t>& values) override;

  SdkError ClearFault(uint16_t slave) override;

  SdkError OpenTactile(uint16_t slave) override;
  SdkError CloseTactile(uint16_t slave) override;
  SdkError ZeroTactile(uint16_t slave) override;

  void SetJointsCallback(JointsCallback cb) override;
  void SetHandStateCallback(HandStateCallback cb) override;
  void SetTactileDataCallback(TactileDataCallback cb) override;

  FirmwareUpdateError BootUpdate(const std::string& filename,
                                 std::function<void(int)> progress) override;
  bool QueryFirmwareUpdateResults(FirmwareUpdateResults* results) override;

 private:
  friend struct ProtocolTestAccess;
  // Modbus-over-CANFD transport
  bool SendFrame(uint32_t can_id, const uint8_t* data, uint8_t len);
  bool RecvFrame(uint32_t* can_id, uint8_t* data, uint8_t* len, int timeout_ms);

  SdkError ReadRegisters(uint16_t slave, int addr, int count,
                         std::vector<uint8_t>* out_bytes, int func_code = 0x04,
                         int timeout_ms = 100);
  SdkError WriteRegisters(uint16_t slave, int addr,
                          const std::vector<uint8_t>& data,
                          int timeout_ms = 100);

  SdkError WriteSingleRegister(uint16_t slave, int addr, uint16_t value,
                               int timeout_ms = 100);
  SdkError WaitInputResult(uint16_t slave, int addr, int baseline = -1);
  SdkError AccessParameters(uint16_t slave, int command_addr,
                            int parameter_addr, std::vector<uint16_t>* values,
                            bool write);

  bool DetectNode(uint8_t slave_id, int timeout_ms = 500);
  bool EstablishConnection(uint8_t slave_id, int timeout_ms = 100);
  void DeleteConnection(uint16_t slave);

  SdkError ReadInputBytes(uint16_t slave, int addr, int count,
                          std::vector<uint8_t>* bytes);
  std::vector<JointData> GetJoints(uint16_t slave);
  HandData GetHandInfo(uint16_t slave, bool* ok = nullptr);
  std::map<TactileSensorId, TactileData> GetTactileData(uint16_t slave);

  SdkError WriteTactileControl(uint16_t slave, uint16_t command);
  void EnsurePollStarted();
  void StopPoll();
  void PollLoop();

  std::unique_ptr<CANFDDriver> driver_;
  std::mutex io_mutex_;
  uint8_t src_id_ = 0x0A;
  std::atomic<bool> connected_{false};

  std::thread poll_thread_;
  std::atomic<bool> poll_running_{false};
  std::atomic<bool> poll_stop_{false};

  ProductConfig config_;
  std::map<uint16_t, HandControlMode> hand_modes_;
  std::map<uint16_t, std::map<JointId, HandControlMode>> joint_modes_;
  std::map<uint16_t, ConnectedHand> hands_;
  std::map<uint16_t, bool> tactile_open_hands_;
  mutable std::mutex hands_mutex_;
  std::vector<uint16_t> TargetSlaves(uint16_t slave);
  std::mutex command_mutex_;

  // Callbacks
  JointsCallback joints_cb_;
  HandStateCallback hand_state_cb_;
  TactileDataCallback tactile_cb_;
  mutable std::mutex cb_mutex_;
};

}  // namespace internal
}  // namespace ghand

#endif  // SRC_COMM_CANFD_COMM_H_
