// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#ifndef SRC_INTERNAL_PRODUCT_CONFIG_H_
#define SRC_INTERNAL_PRODUCT_CONFIG_H_

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "ghand/types.h"

namespace ghand {
namespace internal {

enum class JointCommandFormat {
  UNSPECIFIED,  // Product configuration has not been loaded.
  BASIC,        // BBhhh: mode, state, angle, velocity, current.
  WITH_GAINS,   // BBhhhHH: BASIC followed by kp, kd.
};

// H + warning bytes + fault bytes + critical bytes + h.
// State is uint16_t; temperature is int16_t. No alignment padding.
struct HandFeedbackFormat {
  uint8_t warning_bytes;
  uint8_t fault_bytes;
  uint8_t critical_bytes;
};

/**
 * @brief Configuration for a single tactile region
 */
struct TactileRegionConfig {
  std::string id;
  int sensor_count = 0;
};

/**
 * @brief Product hardware configuration
 *
 * JSON hardware configuration combined with built-in protocol differences.
 */
struct ProductConfig {
  ProductType product_type = ProductType::GHand5;
  std::string model;
  std::string name;
  std::vector<std::string> aliases;
  std::vector<JointId> valid_joints;
  std::map<JointId, std::pair<float, float>> joint_limits;
  bool has_tactile = false;
  std::vector<TactileRegionConfig> tactile_regions;

  JointCommandFormat joint_command_format = JointCommandFormat::UNSPECIFIED;
  HandFeedbackFormat hand_feedback_format = {0, 0, 0};
  bool supports_mit = false;
  bool supports_loop_type = false;

  int mode_register = 0x0260;
  int stop_register = 0x0260;
  int tactile_control_register = 0x0020;
};

}  // namespace internal
}  // namespace ghand

#endif  // SRC_INTERNAL_PRODUCT_CONFIG_H_
