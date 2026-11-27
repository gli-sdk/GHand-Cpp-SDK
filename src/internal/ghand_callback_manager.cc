// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#include "ghand_callback_manager.h"

#include <chrono>
#include <cmath>
#include <iomanip>
#include <sstream>

#include "ghand/logging.h"
#include "logging_macros.h"

namespace ghand {
namespace internal {

namespace {
const JointData* FindJointById(const std::vector<JointData>& joints,
                               JointId id) {
  for (const auto& j : joints) {
    if (j.id == id) return &j;
  }
  return nullptr;
}
}  // namespace

void GHandCallbackManager::SetJointsCallback(uint16_t slave,
                                             JointsCallback callback) {
  std::lock_guard<std::mutex> lock(data_mutex_);
  if (callback) {
    joints_callbacks_[slave] = callback;
  } else {
    joints_callbacks_.erase(slave);
  }
}

void GHandCallbackManager::SetHandStateCallback(uint16_t slave,
                                                HandStateCallback callback) {
  std::lock_guard<std::mutex> lock(data_mutex_);
  if (callback) {
    hand_state_callbacks_[slave] = callback;
  } else {
    hand_state_callbacks_.erase(slave);
  }
}

void GHandCallbackManager::SetTactileDataCallback(
    uint16_t slave, TactileDataCallback callback) {
  std::lock_guard<std::mutex> lock(data_mutex_);
  if (callback) {
    tactile_data_callbacks_[slave] = callback;
  } else {
    tactile_data_callbacks_.erase(slave);
  }
}

void GHandCallbackManager::UpdateJoints(uint16_t slave,
                                        const std::vector<JointData>& joints) {
  JointsCallback callback;
  std::vector<JointData> payload;
  {
    std::lock_guard<std::mutex> lock(data_mutex_);
    SlaveCache& cache = caches_[slave];
    if (!cache.FeedbackAllowed()) return;
    const auto it = joints_callbacks_.find(slave);
    if (it != joints_callbacks_.end()) {
      // Change detection is based on the "last actually delivered value", not
      // on the previous polled frame.
      if (HasJointDataChanged(cache, joints)) {
        callback = it->second;
        cache.delivered_joints =
            joints;  // Advance the baseline only when delivering
        cache.last_joint_callback_time = std::chrono::steady_clock::now();
        payload = joints;  // Always deliver the full joint set, not a subset
      }
    }
    cache.joints = joints;
    cache.has_joints = true;
  }

  if (callback) {
    callback(payload);
  }
}

void GHandCallbackManager::UpdateTemperature(
    uint16_t slave, const HandData* temperature, const HandRuntimeState* machine) {
  HandStateCallback callback;
  {
    std::lock_guard<std::mutex> lock(data_mutex_);
    SlaveCache& cache = caches_[slave];
    // A failed read cannot establish that a confirmed self-test ended.
    if (!machine && cache.machine_known &&
        cache.machine == HandRuntimeState::POWER_ON_SELF_TEST) {
      return;
    }
    const bool machine_changed =
        machine && (!cache.machine_known || cache.machine != *machine);
    cache.machine_known = machine != nullptr;
    if (machine) cache.machine = *machine;
    if (!cache.FeedbackAllowed()) {
      cache.has_joints = false;
      cache.has_state = false;
      cache.has_tactile = false;
      cache.delivered_joints.clear();
      return;
    }
    if (!temperature) return;
    const auto it = hand_state_callbacks_.find(slave);
    if (it != hand_state_callbacks_.end()) {
      // Change detection runs against the previous cached state, so check
      // before overwriting it.
      if (machine_changed || !cache.has_state ||
          HasTemperatureChanged(cache, *temperature)) {
        callback = it->second;
        cache.last_temp_callback_time = std::chrono::steady_clock::now();
      }
    }
    cache.state = *temperature;
    cache.has_state = true;
  }
  if (callback) {
    callback(*temperature);
  }
}

void GHandCallbackManager::UpdateTactileData(
    uint16_t slave, const std::map<TactileSensorId, TactileData>& data) {
  TactileDataCallback callback;
  {
    std::lock_guard<std::mutex> lock(data_mutex_);
    SlaveCache& cache = caches_[slave];
    if (!cache.FeedbackAllowed()) return;
    cache.tactile = data;
    cache.has_tactile = true;
    const auto it = tactile_data_callbacks_.find(slave);
    if (it != tactile_data_callbacks_.end()) {
      callback = it->second;
    }
  }
  if (callback) {
    callback(data);
  }
}

// Polling access

ResultOf<HandData> GHandCallbackManager::GetHandData(uint16_t slave) const {
  std::lock_guard<std::mutex> lock(data_mutex_);
  const auto it = caches_.find(slave);
  if (it == caches_.end() || !it->second.FeedbackAllowed() ||
      !it->second.has_state) {
    return {SdkError::DEVICE_REJECTED, "state feedback is unavailable"};
  }
  return it->second.state;
}

ResultOf<std::vector<JointData>> GHandCallbackManager::GetJointsData(
    uint16_t slave) const {
  std::lock_guard<std::mutex> lock(data_mutex_);
  const auto it = caches_.find(slave);
  if (it == caches_.end() || !it->second.FeedbackAllowed() ||
      !it->second.has_joints) {
    return {SdkError::DEVICE_REJECTED, "joints feedback is unavailable"};
  }
  return it->second.joints;
}

ResultOf<std::map<TactileSensorId, TactileData>>
GHandCallbackManager::GetTactileData(uint16_t slave) const {
  std::lock_guard<std::mutex> lock(data_mutex_);
  const auto it = caches_.find(slave);
  if (it == caches_.end() || !it->second.FeedbackAllowed() ||
      !it->second.has_tactile) {
    return {SdkError::DEVICE_REJECTED, "tactile feedback is unavailable"};
  }
  return it->second.tactile;
}

bool GHandCallbackManager::HasJointDataChanged(
    const SlaveCache& cache, const std::vector<JointData>& joints) {
  // First delivery
  if (cache.delivered_joints.empty()) {
    return true;
  }
  // 1. State/error changes -> deliver immediately
  for (const auto& joint : joints) {
    const JointData* previous = FindJointById(cache.delivered_joints, joint.id);
    if (previous == nullptr) {
      return true;
    }
    if (joint.state != previous->state || joint.error != previous->error ||
        joint.control_mode != previous->control_mode ||
        joint.loop_type != previous->loop_type) {
      return true;
    }
  }

  // 2. Accumulated angle change relative to the "last delivered value"
  //    exceeds the threshold.
  for (const auto& joint : joints) {
    const JointData* previous = FindJointById(cache.delivered_joints, joint.id);
    if (previous != nullptr &&
        std::abs(joint.angle - previous->angle) > kJointAngleThreshold) {
      return true;
    }
  }
  // 3. Freshness fallback: force delivery if no data has been delivered
  //    for more than 100 ms.
  auto now = std::chrono::steady_clock::now();
  auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
      now - cache.last_joint_callback_time);
  if (age.count() > kDataFreshnessMs) {
    return true;
  }
  return false;
}

bool GHandCallbackManager::HasTemperatureChanged(const SlaveCache& cache,
                                                 const HandData& temperature) {
  // 1. State or error changes trigger immediately
  if (temperature.joints_state != cache.state.joints_state ||
      temperature.error_warn != cache.state.error_warn ||
      temperature.error_fault != cache.state.error_fault ||
      temperature.error_critical != cache.state.error_critical) {
    GHAND_LOG_DEBUG("Hand state change detected: "
                    << ghand::ToString(temperature.joints_state));
    return true;
  }

  // 2. Temperature change triggers (>1degC)
  int temp_diff = std::abs(temperature.temperature - cache.state.temperature);
  if (temp_diff > kTemperatureThreshold) {
    return true;
  }

  // 3. Data freshness check (100ms)
  auto now = std::chrono::steady_clock::now();
  auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
      now - cache.last_temp_callback_time);
  if (age.count() > kDataFreshnessMs) {
    return true;
  }

  return false;
}

void GHandCallbackManager::Clear() {
  std::lock_guard<std::mutex> lock(data_mutex_);
  joints_callbacks_.clear();
  hand_state_callbacks_.clear();
  tactile_data_callbacks_.clear();
  caches_.clear();
}
void GHandCallbackManager::RenameHand(uint16_t from, uint16_t to) {
  if (from == to) return;
  std::lock_guard<std::mutex> lock(data_mutex_);
  if (joints_callbacks_.count(from)) {
    joints_callbacks_[to] = joints_callbacks_[from];
    joints_callbacks_.erase(from);
  }
  if (hand_state_callbacks_.count(from)) {
    hand_state_callbacks_[to] = hand_state_callbacks_[from];
    hand_state_callbacks_.erase(from);
  }
  if (tactile_data_callbacks_.count(from)) {
    tactile_data_callbacks_[to] = tactile_data_callbacks_[from];
    tactile_data_callbacks_.erase(from);
  }
  if (caches_.count(from)) {
    if (!caches_.count(to)) caches_[to] = std::move(caches_[from]);
    caches_.erase(from);
  }
}

}  // namespace internal
}  // namespace ghand
