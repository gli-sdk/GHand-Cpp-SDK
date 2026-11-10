// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#ifndef SRC_COMM_DEVICE_DATA_H_
#define SRC_COMM_DEVICE_DATA_H_

#include "ghand/types.h"

namespace ghand {
namespace internal {

// One whole-hand motion command; configuration operations remain separate.
struct DeviceCommand {
  HandControlMode mode = HandControlMode::POSITION;
  std::vector<JointCommand> joints;
};

// Real-time feedback. The reader determines which blocks were acquired.
struct DeviceFeedback {
  HandData hand{};
  std::vector<JointData> joints;
  std::map<TactileSensorId, TactileData> tactile;
};

}  // namespace internal
}  // namespace ghand

#endif  // SRC_COMM_DEVICE_DATA_H_
