// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#ifndef INCLUDE_GHAND_GHAND_H_
#define INCLUDE_GHAND_GHAND_H_

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "ghand/export.h"
#include "ghand/result.h"
#include "ghand/types.h"
#include "ghand/version.h"

namespace ghand {

// Forward declarations of internal implementation types
namespace internal {
class GHandImpl;
struct HandFactory;
}  // namespace internal

class Master;

// Callback type definitions. A callback is registered on one hand (see
// GHand::SetJointsCallback) and only receives that hand's data.
// Callbacks run synchronously on the communication thread. Return promptly
// and avoid blocking or time-consuming work. For heavier processing, use the
// corresponding pull API on an application thread to read the latest data.
using JointsCallback =
    std::function<void(const std::vector<JointData>& joints)>;
using HandStateCallback = std::function<void(const HandData& state)>;
using TactileDataCallback =
    std::function<void(const std::map<TactileSensorId, TactileData>& data)>;

#ifdef _WIN32
#pragma warning(push)
#pragma warning(disable : 4251)
#endif

/**
 * @brief One dexterous hand on a connected bus.
 *
 * Hands belong to the Master that discovered them; user code only holds a
 * non-owning pointer. A GHand* stays valid from the Connect() that returned it
 * until the next Connect()/Disconnect() on that Master, or until the Master is
 * destroyed.
 *
 * Every action names its hand through the object itself, so no slave index is
 * passed to the calls.
 */
class GHAND_API GHand {
 public:
  ~GHand();

  GHand(const GHand&) = delete;
  GHand& operator=(const GHand&) = delete;
  GHand(GHand&&) = delete;
  GHand& operator=(GHand&&) = delete;

  // Identity, as reported when the hand was discovered.
  uint16_t GetSlaveIndex() const { return slave_index_; }
  HandType GetHandType() const { return hand_type_; }

  /**
   * @brief Re-read this hand's device info from the device (bus round-trip).
   */
  ResultOf<DeviceInfo> GetDeviceInfo();

  // Motion control
  /**
   * @brief Control joint movement on this hand.
   *
   * The new protocol uses degrees, velocity and current percentages, and MIT
   * gains. Modbus fills omitted joints with stopped entries; EtherCAT retains
   * their previous commands. CUSTOM inherits each hand's previous joint modes.
   *
   * @param joints JointData command list
   * @param mode How the command is interpreted. Defaults to POSITION.
   */
  Result MoveJoints(const std::vector<JointCommand>& joints,
                    HandControlMode mode = HandControlMode::POSITION);

  /**
   * @brief Stop this hand's motion immediately
   */
  Result Stop();

  /**
   * @brief Send a command to disable this hand.
   *
   * Requires an active connection. Call from an application thread.
   * @return Command submission status. To check the reported joint enable
   *     state, read joints_state from GetHandData() after feedback updates.
   *     For individual joints, read JointData::state from GetJointsData().
   */
  Result DisableHand();

  /**
   * @brief Read this hand's runtime state from the device.
   *
   * Requires an active connection and performs a synchronous bus read.
   * Call from an application thread.
   * @return State on success or the read failure in code/message.
   */
  ResultOf<HandRuntimeState> GetHandStateMachine();

  /**
   * @brief Read stall tolerances for all 13 active joints, keyed by JointId.
   *
   * Performs synchronous bus I/O. Call from an application thread.
   * @return Values on success, NOT_CONNECTED without an active connection,
   *     or NOT_SUPPORTED on GHandLite1 or with a transport other than EtherCAT.
   *     Device and communication failures are reported in code/message.
   */
  ResultOf<std::map<JointId, uint8_t>> GetStallTolerances();

  /**
   * @brief Write stall tolerances on a connected EtherCAT hand other than
   *     GHandLite1. Call from an application thread.
   * @param values One entry for each of the 13 active joints.
   * @return INVALID_ARGUMENT if the joint set is incorrect. Connection,
   *     support, and device errors are reported as in GetStallTolerances().
   */
  Result SetStallTolerances(const std::map<JointId, uint8_t>& values);

  /**
   * @brief Read PID parameters from the device on an application thread.
   *
   * Supported over EtherCAT except on GHandLite1, and on GHand5 over RS485
   * and CANFD. Requires an active connection.
   * @return 39 uint16 values (Kp, Ki, Kd for each of the 13 active joints in
   *     protocol joint order) on success, or the failure in code/message.
   */
  ResultOf<std::vector<uint16_t>> GetPidParameters();

  /**
   * @brief Write PID parameters to the device on an application thread.
   *
   * Has the same connection and product requirements as GetPidParameters().
   * @param values Exactly 39 values in the order returned by GetPidParameters().
   * @return INVALID_ARGUMENT for an incorrect value count. Other failures,
   *     including unsupported product or transport, are reported in code/message.
   */
  Result SetPidParameters(const std::vector<uint16_t>& values);

  /**
   * @brief Request fault clearing on this hand.
   *
   * Requires an active connection and performs synchronous bus I/O.
   * Call from an application thread.
   * @return Fault-clear command result. After feedback updates, read
   *     GetHandData() to check the reported fault flags.
   */
  Result ClearFault();

  // Tactile commands are intended for hands with tactile sensors. They require
  // an active connection and perform synchronous bus I/O. Call from an
  // application thread. Inspect code/message on failure (including
  // NOT_CONNECTED if the connection is down).
  /// @brief Enable tactile acquisition on this hand.
  Result OpenTactile();
  /// @brief Disable tactile acquisition on this hand.
  Result CloseTactile();
  /// @brief Send the zeroing command to this hand's tactile sensors.
  Result ZeroTactile();

  // Configuration
  /**
   * @brief Rename this hand's RS485/CANFD slave ID.
   *
   * Takes effect immediately but is not persisted: the device returns to the
   * default 0x31/0x32 after the next power-up.
   */
  Result SetSlaveId(uint8_t new_slave_id);

  /**
   * @brief Set this hand's RS485 baud rate (saved, effective after power-up)
   * Power-cycle the device after success, then reconnect using
   * Master::Connect(device_name, slave_id, baud_rate). The host rate is not
   * changed by this call. Default: RS485BaudRate::RATE_1000000.
   */
  Result SetBaudrateConfig(RS485BaudRate baud_rate);

  /**
   * @brief Set this hand's CAN-FD bit timing (saved, effective after power-up)
   * Power-cycle the device after success, then reconnect using
   * Master::Connect(device_name, slave_id, timing). The host timing is not
   * changed by this call. Default: CANFDBitTiming::TIMING_1M_5M.
   */
  Result SetBaudrateConfig(CANFDBitTiming timing);

  // Data (push): callbacks fire only for this hand and pause during power-on
  // self-test, then resume automatically.
  // Callbacks run synchronously on the communication thread. Return promptly
  // and avoid blocking or time-consuming work. For heavier processing, read
  // the latest cached data on an application thread using the pull APIs below.
  void SetJointsCallback(JointsCallback cb);
  void SetHandDataCallback(HandStateCallback cb);
  void SetTactileDataCallback(TactileDataCallback cb);

  // Data (pull): latest cached data, no hardware read triggered.
  // All three return DEVICE_REJECTED while the internally cached runtime state
  // is POWER_ON_SELF_TEST.
  ResultOf<HandData> GetHandData();
  ResultOf<std::vector<JointData>> GetJointsData();
  ResultOf<std::map<TactileSensorId, TactileData>> GetTactileData();

  /**
   * @brief Update this hand's firmware.
   * Currently requires EtherCAT with this hand as the only device at index 1.
   * Returns UPDATE_IN_PROGRESS if another EtherCAT firmware update is active
   * in this process.
   * Returns NO_UPGRADE_RESULT if the query succeeds and a device result is 4.
   * Returns QUERY_FAILED if the result query fails or returns an invalid value.
   */
  FirmwareUpdateError BootUpdate(const std::string& filename,
                                 std::function<void(int)> progress_callback);

 private:
  friend class Master;
  friend struct internal::HandFactory;
  GHand(internal::GHandImpl* impl, uint16_t slave_index, HandType hand_type);

  internal::GHandImpl* impl_;
  uint16_t slave_index_;
  HandType hand_type_;
};

/**
 * @brief Session with one GHand bus.
 *
 * Owns the connection and the hands found on it.
 * Connection-level calls (connect, disconnect, discovery)
 * live here; everything a single hand does lives on GHand.
 */
class GHAND_API Master {
 public:
  static std::unique_ptr<Master> Create(
      ProductType product_type = ProductType::GHand5,
      CommType comm_type = CommType::ETHERCAT);
  ~Master();

  Master(const Master&) = delete;
  Master& operator=(const Master&) = delete;
  Master(Master&&) = delete;
  Master& operator=(Master&&) = delete;

  // Connection management
  /**
   * @brief Connect to a bus and enumerate the hands on it.
   * Uses RS485 1,000,000 bps or CAN-FD arbitration 1 Mbit/s / data 5 Mbit/s.
   * For a device configured to another rate, use the typed overload below.
   * @param device_name Device name; "auto" probes every adapter and uses the
   *     first bus that carries a hand
   * @param slave_id RS485/CANFD slave ID used for this connection; 0 scans
   *     the default IDs 0x31 and 0x32 and manages every hand it finds
   * @return The hands found on the bus. Empty on failure, with the reason in
   *     code/message.
   */
  ResultOf<std::vector<GHand*>> Connect(const std::string& device_name = "auto",
                                        uint8_t slave_id = 0);

  /**
   * @brief Connect to an RS485 device using a typed baud-rate selection.
   * @param baud_rate Must match the device's active rate. After a successful
   *     SetBaudrateConfig, power-cycle the device before connecting at the new
   * rate.
   */
  ResultOf<std::vector<GHand*>> Connect(const std::string& device_name,
                                        uint8_t slave_id,
                                        RS485BaudRate baud_rate);

  /**
   * @brief Connect to a CAN-FD device using a typed bit-timing profile.
   * @param timing Must match the device's active profile. After a successful
   *     SetBaudrateConfig, power-cycle the device before connecting at the new
   * timing.
   */
  ResultOf<std::vector<GHand*>> Connect(const std::string& device_name,
                                        uint8_t slave_id,
                                        CANFDBitTiming timing);

  /**
   * @brief Close the session and clear its callback registrations.
   *
   * Call from an application thread outside SDK callbacks. This may wait for
   * communication to stop. All previously returned GHand pointers are
   * invalidated, including when the backend reports a failure.
   * @return Success if already disconnected or if the backend closes normally.
   *     Returns TRANSPORT_ERROR if the backend reports a failure.
   */
  Result Disconnect();

  /**
   * @brief Return the backend's current connection flag.
   *
   * Can be called before Connect(). This is a snapshot. Use device I/O to
   * verify that a specific hand is responding.
   */
  bool IsConnected() const;

  /**
   * @brief Enumerate adapters for this Master's transport.
   *
   * No active connection is required. Call from an application thread.
   * @return Adapter names usable with Connect(), mapped to descriptions.
   *     An empty map means no adapters were reported.
   */
  std::map<std::string, std::string> SearchAdapters();

  // Serialize hand lookup and use of borrowed pointers with Connect(),
  // Disconnect(), and Master destruction. Each ends the pointers' lifetime.
  /// @brief Return a copy of the current hand list, empty without a session.
  std::vector<GHand*> hands() const;
  /// @brief Return the first hand of this type, or nullptr if absent or NONE.
  GHand* hand(HandType type) const;
  /// @brief Return the hand with this slave index, or nullptr if absent or 0.
  GHand* hand(uint16_t slave_index) const;

 private:
  Master(ProductType product_type, CommType comm_type);

  std::unique_ptr<internal::GHandImpl> impl_;
  std::vector<std::unique_ptr<GHand>> hands_;
};

}  // namespace ghand

#ifdef _WIN32
#pragma warning(pop)
#endif

#endif  // INCLUDE_GHAND_GHAND_H_
