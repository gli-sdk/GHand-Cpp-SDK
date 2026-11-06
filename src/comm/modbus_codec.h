// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#ifndef SRC_COMM_MODBUS_CODEC_H_
#define SRC_COMM_MODBUS_CODEC_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "ghand/types.h"
#include "product_config.h"

namespace ghand {
namespace internal {

constexpr uint16_t kHandFeedbackRegister = 0x1051;

size_t JointCommandBytes(JointCommandFormat format);
size_t HandFeedbackBytes(const HandFeedbackFormat& format);

// Derive an active joint's address in product configuration order.
bool GetJointControlAddress(const ProductConfig& config, JointId joint,
                            uint16_t* address);

// Poll an input mailbox; a repeated terminal value is accepted after 300 ms.
bool WaitCommandMailbox(const std::function<bool(uint16_t*)>& read,
                        int baseline = -1, int timeout_ms = 2000);
bool WaitConnectionState(const std::function<bool(uint16_t*)>& read);

// Convert a list of big-endian uint16 registers to bytes.
std::vector<uint8_t> RegistersToBytes(const std::vector<uint16_t>& registers);

// Derive the contiguous feedback span from hand format and joint order.
bool GetJointInputSpan(const ProductConfig& config, uint16_t* start_addr,
                       int* count);

// Parse device name from 16 bytes (8 registers).
std::string ParseDeviceName(const uint8_t* raw_bytes, size_t len = 16);

// Parse firmware version from 16 bytes (8 registers).
std::string ParseFirmwareVersion(const uint8_t* raw_bytes, size_t len = 16);

// Parse packed firmware version from one uint16 register.
std::string ParsePackedFirmwareVersion(uint16_t raw);

// Parse serial number from 16 bytes (8 registers).
uint32_t ParseSerialNumber(const uint8_t* raw_bytes, size_t len = 16);

// Parse product serial number from 19 ASCII bytes.
std::string ParseAsciiSerialNumber(const uint8_t* raw_bytes, size_t len = 19);

// Parse hand type from 2 bytes (1 register).
// Returns 0 for unknown, 1 for left hand, 2 for right hand.
uint8_t ParseHandType(const uint8_t* raw_bytes, size_t len = 2);

// Parse product-specific feedback into the common, zero-filled HandData.
HandData ParseHandInfo(const uint16_t* raw, size_t count,
                      const HandFeedbackFormat& format);

// Parse 5 input registers into JointData.
JointData ParseJointData(const uint16_t* raw, JointId joint_id);

// Parse joint data for all valid joints from a contiguous register block.
// The block is assumed to start at register 0x105F and contain
// (max_joint_id + 1) * 5 registers for GHand5.
std::vector<JointData> ParseJoints(const uint16_t* raw, size_t count,
                                   const std::vector<JointId>& valid_joints);

std::vector<JointData> ParseJoints(const uint16_t* raw, size_t count,
                                   const ProductConfig& config,
                                   uint16_t start_addr);

// Parse tactile state and error from the first register (0x111A).
// Returns (state_byte, error_byte).
std::pair<uint8_t, uint8_t> ParseTactileStateError(uint16_t first_reg);

// Parse resultant force (Fx, Fy, Fz) for a tactile region.
// raw: first 16 registers starting at 0x111A.
// region_index: 0=THUMB, 1=FF, 2=MF, 3=RF, 4=LF.
std::vector<float> ParseTactileResultant(const uint16_t* raw, int region_index);

// Parse distributed force data from raw bytes.
// count: Number of tactile points for this region.
std::vector<float> ParseTactileDistributed(const uint8_t* data_bytes,
                                           size_t byte_len, int count);

// Encode BBhhh[HH] into holding registers, applying the configuration's mode mask.
std::vector<uint16_t> EncodeJointCommand(const JointCommand& joint,
                                       const ProductConfig& config);

// Complete Modbus hand frame, including stopped entries for omitted joints.
std::vector<uint16_t> EncodeHandCommand(
    const std::vector<JointCommand>& joints, HandControlMode mode,
    const ProductConfig& config,
    const std::map<JointId, HandControlMode>& modes);

// EtherCAT RPDO: hand mode/enable followed by product-specific joint commands.
std::vector<uint8_t> EncodeEthercatCommand(
    const ProductConfig& config, HandControlMode mode, bool enabled,
    const std::map<JointId, JointCommand>& commands);

}  // namespace internal
}  // namespace ghand

#endif  // SRC_COMM_MODBUS_CODEC_H_
