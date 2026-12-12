// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#ifndef SRC_COMM_PROTOCOL_CONSTANTS_H_
#define SRC_COMM_PROTOCOL_CONSTANTS_H_

#include <cstdint>

namespace ghand {
namespace internal {
namespace protocol {

constexpr uint16_t kMailboxBusy = 0x0001;
constexpr uint16_t kMailboxSuccess = 0x0100;
// Both values are treated as terminal rejections by the SDK.
constexpr uint16_t kMailboxRejectionCode2 = 0x0200;
constexpr uint16_t kMailboxRejectionCode3 = 0x0300;
constexpr int kCommandTimeoutMs = 2000;
constexpr int kCommandPollIntervalMs = 20;
// Allow time for an old terminal result to be replaced by the new result.
constexpr int kUnchangedMailboxGracePeriodMs = 300;

constexpr uint16_t kConnectionStateMask = 0x00FF;
constexpr uint16_t kConnectionReady = 1;
constexpr uint16_t kConnectionRejected = 3;
constexpr int kConnectionTimeoutMs = 2000;
constexpr int kConnectionPollIntervalMs = 50;

// Holding registers shared by CANFD and RS485.
constexpr uint16_t kConnectionControlRegister = 0x0000;
constexpr uint16_t kSlaveIdRegister = 0x0003;
constexpr uint16_t kBaudrateConfigRegister = 0x0004;
constexpr uint16_t kClearFaultRegister = 0x001F;
constexpr uint16_t kPidCommandRegister = 0x0021;
constexpr uint16_t kPidParametersRegister = 0x0315;

// Input registers shared by CANFD and RS485.
constexpr uint16_t kSerialNumberRegister = 0x1000;
constexpr uint16_t kDeviceNameRegister = 0x100A;
constexpr uint16_t kHandTypeRegister = 0x1012;
constexpr uint16_t kSoftwareVersionRegister = 0x1019;
constexpr uint16_t kPositionSensorVersionRegister = 0x101A;
constexpr uint16_t kTactileSensorVersionRegister = 0x101B;
constexpr uint16_t kMotorDriverVersionRegister = 0x101C;
constexpr uint16_t kFirmwarePackageVersionRegister = 0x101D;
constexpr uint16_t kThumbTactileVersionRegister = 0x101E;
constexpr uint16_t kFingerTactileVersionRegister = 0x101F;
constexpr uint16_t kConnectResultRegister = 0x1026;
constexpr uint16_t kClearFaultResultRegister = 0x1027;
constexpr uint16_t kTactileControlResultRegister = 0x1028;
constexpr uint16_t kSetSlaveIdResultRegister = 0x1029;
constexpr uint16_t kSetBaudrateResultRegister = 0x102A;
constexpr uint16_t kConnectionStateRegister = 0x1047;
constexpr uint16_t kHandRuntimeStateRegister = 0x1048;
constexpr uint16_t kHandFeedbackRegister = 0x1051;
constexpr uint16_t kTactileFeedbackRegister = 0x111A;

constexpr int kCommandResultRegisterOffset = 0x100A;

}  // namespace protocol
}  // namespace internal
}  // namespace ghand

#endif  // SRC_COMM_PROTOCOL_CONSTANTS_H_
