// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#include "ethercat_comm.h"

#ifdef _WIN32
#pragma warning(disable : 4005)
#include <windows.h>
#else
#include <errno.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#include <soem/soem.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

#include "callback_guard.h"
#include "ghand/logging.h"
#include "logging_macros.h"
#include "register_codec.h"

constexpr int kEcTimeoutMon = 500;
constexpr int kSdoWriteSettleMs = 20;
constexpr int kFirmwarePrepareTimeoutMs = 60 * 1000;
constexpr int kFirmwareResetReadyPollMs = 500;
constexpr int kFirmwareResetReadyTimeoutMs = 5 * 60 * 1000;
constexpr int kFirmwareMailboxPollMs = 10;
constexpr int kFirmwareResetDelayMs = 200;
constexpr int kFirmwareQueryPollMs = 500;
constexpr int kFirmwareQueryTimeoutMs = 10 * 1000;

namespace ghand {
namespace internal {

// EtherCAT SDO object dictionary indices
constexpr uint16_t kSdoDeviceName = 0x1008;
constexpr uint16_t kSdoHandType = 0x2001;
constexpr uint16_t kSdoFaultClear = 0x2002;
constexpr uint16_t kSdoStallToleranceIndex = 0x2003;
constexpr uint16_t kSdoTactileControl = 0x2004;
constexpr uint16_t kSdoFirmwareUpdate = 0x2005;
constexpr uint16_t kSdoFirmwareInfo = 0x2007;
constexpr uint16_t kSdoPidParametersIndex = 0x2008;
constexpr uint16_t kSdoSerialNumber = 0x2009;
constexpr uint16_t kSdoRuntimeState = 0x200A;
constexpr int kRuntimeStatePollUs = 50000;
constexpr int kRuntimeStateReceiveTimeoutUs = 1000;
constexpr int kCyclicRuntimeStateReceiveTimeoutUs = 20000;
constexpr int kMailboxWorkLimit = 4;

// SDO subindices

constexpr size_t kEthercatJointTpdoSize = 10;

const std::array<JointId, 13> kStallToleranceJoints = {
    {JointId::THUMB_MCP, JointId::THUMB_TMC_FE, JointId::THUMB_TMC_AA,
     JointId::THUMB_TMC_PS, JointId::FF_PIP, JointId::FF_MCP,
     JointId::FF_MCP_AA, JointId::MF_PIP, JointId::MF_MCP, JointId::RF_PIP,
     JointId::RF_MCP, JointId::LF_PIP, JointId::LF_MCP}};

namespace {

struct FileCloser {
  void operator()(FILE* fp) const {
    if (fp != nullptr) {
      std::fclose(fp);
    }
  }
};

using FilePtr = std::unique_ptr<FILE, FileCloser>;

std::string ByteArrayString(const std::uint8_t* data, size_t size) {
  std::string result;
  for (size_t i = 0; i < size && data[i] != 0; ++i) {
    result.push_back(static_cast<char>(data[i]));
  }
  return result;
}

bool UsesLite1Layout(const ProductConfig& config) {
  return config.product_type == ProductType::GHandLite1;
}

size_t HandHeaderSize(const ProductConfig& config) {
  if (config.joint_command_format == JointCommandFormat::UNSPECIFIED) return 0;
  return HandFeedbackBytes(config.hand_feedback_format);
}

std::vector<JointId> ControlledJoints(const ProductConfig& config) {
  std::vector<JointId> joints;
  for (JointId joint_id : config.valid_joints) {
    if (config.joint_limits.find(joint_id) != config.joint_limits.end()) {
      joints.push_back(joint_id);
    }
  }
  return joints;
}

size_t EthercatRxpdoSize(const ProductConfig& config) {
  if (config.joint_command_format == JointCommandFormat::UNSPECIFIED) return 0;
  return ControlledJoints(config).size() *
             JointCommandBytes(config.joint_command_format) + 2;
}

size_t EthercatTxpdoSize(const ProductConfig& config) {
  const size_t header_size = HandHeaderSize(config);
  if (header_size == 0) return 0;
  size_t size = header_size +
                config.valid_joints.size() * kEthercatJointTpdoSize;
  if (config.has_tactile) {
    size += 2;
    for (size_t i = 0; i < config.tactile_regions.size(); ++i) {
      int count = config.tactile_regions[i].sensor_count;
      size += 6 + count * 3;
    }
  }
  return size;
}

}  // namespace

struct EtherCATComm::SoemState {
  struct RuntimeSample {
    HandRuntimeState state;
    std::chrono::steady_clock::time_point received_at;
  };

  // Both are accessed under rt_context_mutex_ while the threads are running.
  std::unordered_map<uint16_t, RuntimeSample> runtime_samples;
  bool recovery_pending = false;
  ecx_contextt ctx{};
  bool context_open = false;
  // Guarded by mailbox_mutex_.
  bool sdo_available = false;
  uint8_t io_map[4096] = {0};
  std::thread cyclic_thread;
  std::thread monitor_thread;
};

// Static member definitions
EtherCATComm* EtherCATComm::foe_instance_ = nullptr;
static std::atomic<bool> print_debug_info{false};
static thread_local const EtherCATComm* cyclic_thread_owner = nullptr;

EtherCATComm::EtherCATComm(const ProductConfig& config)
    : soem_(std::unique_ptr<SoemState>(new SoemState())), config_(config) {
  rxpdo_size_ = EthercatRxpdoSize(config_);
}

EtherCATComm::~EtherCATComm() {
  Disconnect();
}

bool EtherCATComm::StartThreads() {
  if (soem_->cyclic_thread.joinable()) return true;
  dorun_ = 1;
  stop_threads_ = false;
  try {
    soem_->cyclic_thread = std::thread(&EtherCATComm::Ecatthread, this);
#ifdef _WIN32
    SetThreadPriority(soem_->cyclic_thread.native_handle(),
                      THREAD_PRIORITY_TIME_CRITICAL);
#else
    sched_param priority{};
    priority.sched_priority = 40;
    pthread_setschedparam(soem_->cyclic_thread.native_handle(), SCHED_FIFO,
                         &priority);
#endif
    soem_->monitor_thread = std::thread(&EtherCATComm::Ecatcheck, this);
  } catch (const std::system_error& error) {
    StopThreads();
    GHAND_LOG_ERROR("Cannot start EtherCAT threads: " << error.what());
    return false;
  }
  return true;
}

void EtherCATComm::StopThreads() {
  stop_threads_ = true;
  dorun_ = 0;
  if (soem_->cyclic_thread.joinable()) soem_->cyclic_thread.join();
  if (soem_->monitor_thread.joinable()) soem_->monitor_thread.join();
}

std::map<std::string, std::string> EtherCATComm::SearchAdapters() {
  ec_adaptert* adapter = nullptr;
  ec_adaptert* head = nullptr;
  std::map<std::string, std::string> adapter_names;
  adapter_names.clear();

  head = adapter = ec_find_adapters();
  while (adapter != nullptr) {
    if ((std::string(adapter->name).find("Loopback") != std::string::npos)) {
      adapter = adapter->next;
      continue;
    }
    adapter_names.emplace(std::string(adapter->name),
                          std::string(adapter->desc));
    adapter = adapter->next;
  }
  ec_free_adapters(head);
  return adapter_names;
}

SdkError EtherCATComm::SetSlaveId(uint16_t slave, uint8_t slave_id) {
  (void)slave;
  (void)slave_id;
  GHAND_LOG_WARNING("SetSlaveId is not supported on EtherCAT");
  return SdkError::NOT_SUPPORTED;
}

void EtherCATComm::UpdateConfig(const ProductConfig& config) {
  std::lock_guard<std::mutex> lock(command_mutex_);
  if (config_.model == config.model &&
      config_.valid_joints == config.valid_joints)
    return;
  config_ = config;
  joint_commands_.clear();
  hand_modes_.clear();
}

SdkError EtherCATComm::SetBaudrateConfig(uint16_t slave,
                                         uint8_t baudrate_gear) {
  (void)slave;
  (void)baudrate_gear;
  GHAND_LOG_WARNING("SetBaudrateConfig is not supported on EtherCAT");
  return SdkError::NOT_SUPPORTED;
}

int EtherCATComm::Connect(const std::string& device_name, uint8_t slave_id,
                          uint8_t baudrate_gear) {
  if (cyclic_thread_owner == this) return -1;
  (void)slave_id;
  (void)baudrate_gear;
  GHAND_LOG_INFO("EtherCAT connecting to: " << device_name);

  std::lock_guard<std::mutex> lock(context_mutex_);
  if (soem_->context_open) return -1;

  // Step 1: try to acquire device lock (prevent multi-process access)
  std::string lock_path = GetAdapterLockPath(device_name);
  if (!device_lock_.Acquire(lock_path)) {
    GHAND_LOG_ERROR("Adapter " << device_name
                               << " is already locked by another process");
    return -1;  // device already in use
  }

  memset(rxpdo_buffer_, 0, sizeof(rxpdo_buffer_));
  rxpdo_size_ = EthercatRxpdoSize(config_);
  joint_commands_.clear();
  hand_modes_.clear();
  hands_.clear();

  const auto fail_connect = [this](int error) {
    {
      std::lock_guard<std::mutex> lock(mailbox_mutex_);
      soem_->sdo_available = false;
    }
    StopThreads();
    CloseContext();
    hands_.clear();
    rxpdo_buffers_.clear();
    rxpdo_sizes_.clear();
    device_lock_.Release();
    return error;
  };

  ResetContext();
  const int init_result = ecx_init(&soem_->ctx, device_name.c_str());
  // SOEM allocates its mailbox pool before attempting to open the adapter.
  soem_->context_open = true;
  if (init_result <= 0) {
    GHAND_LOG_ERROR("Unable to initialize EtherCAT adapter: " << device_name);
    return fail_connect(-2);
  }

  int config_result = ecx_config_init(&soem_->ctx);
  if (config_result <= 0 || soem_->ctx.slavecount <= 0) {
    GHAND_LOG_ERROR("No devices found on adapter: " << device_name);
    return fail_connect(-3);
  }

  ec_groupt* group = &soem_->ctx.grouplist[0];
  int map_result = ecx_config_map_group(&soem_->ctx, &soem_->io_map, 0);
  if (map_result <= 0) {
    return fail_connect(-4);
  }

  uint16_t safe_op_state =
      ecx_statecheck(&soem_->ctx, 0, EC_STATE_SAFE_OP, EC_TIMEOUTSTATE);

  if (safe_op_state != EC_STATE_SAFE_OP) {
    return fail_connect(-5);
  }

  // The hand firmware serves SDO reads only from SAFE_OP onwards.
  {
    std::lock_guard<std::mutex> lock(mailbox_mutex_);
    soem_->sdo_available = true;
  }
  for (uint16_t si = 1; si <= soem_->ctx.slavecount; ++si) {
    HandType type = GetHandType(si);
    if (type != HandType::LEFT_HAND && type != HandType::RIGHT_HAND) continue;
    ConnectedHand hand;
    hand.slave_index = si;
    hand.hand_type = type;
    hand.device_info = GetDeviceInfo(si);
    hands_.push_back(hand);
  }
  if (hands_.empty()) {
    GHAND_LOG_ERROR("No controllable hands found on adapter: " << device_name);
    return fail_connect(-3);
  }
  rxpdo_size_ = EthercatRxpdoSize(config_);
  rxpdo_buffers_.assign(static_cast<size_t>(soem_->ctx.slavecount) + 1,
                        std::vector<uint8_t>(sizeof(rxpdo_buffer_), 0));
  rxpdo_sizes_.assign(static_cast<size_t>(soem_->ctx.slavecount) + 1, 0);
  for (const auto& hand : hands_) rxpdo_sizes_[hand.slave_index] = rxpdo_size_;

  for (const auto& hand : hands_) {
    auto& entry = soem_->ctx.slavelist[hand.slave_index];
    if (entry.Obytes != rxpdo_size_ ||
        entry.Ibytes != EthercatTxpdoSize(config_)) {
      GHAND_LOG_ERROR(
          "EtherCAT PDO mapping does not match the configured product");
      return fail_connect(-4);
    }
  }

  mappingdone_ = 1;
  dorun_ = 1;
  expectedWKC_ = (group->outputsWKC * 2) + group->inputsWKC;

  ecx_configdc(&soem_->ctx);

  {
    std::lock_guard<std::mutex> lock(mailbox_mutex_);
    soem_->sdo_available = false;
  }

  soem_->ctx.slavelist[0].state = EC_STATE_OPERATIONAL;
  ecx_writestate(&soem_->ctx, 0);

  if (!StartThreads()) {
    return fail_connect(-6);
  }

  uint16_t op_state =
      ecx_statecheck(&soem_->ctx, 0, EC_STATE_OPERATIONAL, EC_TIMEOUTSTATE);
  if (op_state != EC_STATE_OPERATIONAL) {
    return fail_connect(-6);
  }

  {
    std::lock_guard<std::mutex> mailbox_lock(mailbox_mutex_);
    std::lock_guard<std::mutex> rt_lock(rt_context_mutex_);
    for (uint16_t slave = 1; slave <= soem_->ctx.slavecount; ++slave) {
      if (soem_->ctx.slavelist[slave].mbx_proto & ECT_MBXPROT_COE) {
        ecx_slavembxcyclic(&soem_->ctx, slave);
      }
    }
    inOP_ = 1;
    soem_->sdo_available = true;
  }
  is_connected_ = true;

  return 0;
}

int EtherCATComm::Disconnect() {
  if (cyclic_thread_owner == this) {
    GHAND_LOG_ERROR("Disconnect EtherCAT from an application thread");
    return -1;
  }
  {
    std::lock_guard<std::mutex> lock(mailbox_mutex_);
    soem_->sdo_available = false;
  }
  StopThreads();
  std::lock_guard<std::mutex> lock(context_mutex_);
  inOP_ = 0;
  is_connected_ = false;
  dorun_ = 0;

  memset(rxpdo_buffer_, 0, sizeof(rxpdo_buffer_));
  rxpdo_size_ = EthercatRxpdoSize(config_);
  joint_commands_.clear();
  hand_modes_.clear();
  if (soem_->context_open && soem_->ctx.slavecount > 0) {
    soem_->ctx.slavelist[0].state = EC_STATE_INIT;
    ecx_writestate(&soem_->ctx, 0);
  }
  CloseContext();

  hands_.clear();
  rxpdo_buffers_.clear();
  rxpdo_sizes_.clear();
  // Release device lock
  device_lock_.Release();

  return 0;
}

void EtherCATComm::CloseContext() {
  if (!soem_->context_open) return;
  ecx_close(&soem_->ctx);
  soem_->context_open = false;
  ResetContext();
}

void EtherCATComm::ResetContext() {
  std::lock_guard<std::mutex> mailbox_lock(mailbox_mutex_);
  soem_->sdo_available = false;
  soem_->recovery_pending = false;
  soem_->runtime_samples.clear();
  memset(&soem_->ctx, 0, sizeof(ecx_contextt));
  memset(&soem_->io_map, 0, 4096);

  mappingdone_ = 0;
  expectedWKC_ = 0;
  wkc_ = 0;
  cycle_ = 0;
  currentgroup_ = 0;
  dorun_ = 0;
  inOP_ = 0;
  dowkccheck_ = 0;
}

int EtherCATComm::SDORead(std::uint16_t slave, std::uint16_t index,
                          std::uint8_t subindex, int* size, void* data,
                          int timeout) {
  if (!data || !size || cyclic_thread_owner == this) {
    return -1;
  }

  int retries = 3;
  int result = -1;

  while (retries-- > 0) {
    {
      std::lock_guard<std::mutex> mailbox_lock(mailbox_mutex_);
      if (!soem_->sdo_available || slave == 0 ||
          slave > soem_->ctx.slavecount) return -1;
      std::unique_lock<std::mutex> rt_lock(rt_context_mutex_);
      const auto& entry = soem_->ctx.slavelist[slave];
      if (soem_->recovery_pending || entry.islost ||
          entry.mbxhandlerstate == ECT_MBXH_LOST) return -1;
      if (entry.mbxhandlerstate == ECT_MBXH_CYCLIC) rt_lock.unlock();
      result = ecx_SDOread(&soem_->ctx, slave, index, subindex, FALSE, size,
                           data, timeout);
      if (result > 0) break;
    }
    osal_usleep(10000);
  }

  return result;
}

int EtherCATComm::SDOWrite(std::uint16_t slave, std::uint16_t index,
                           std::uint8_t subindex, int size, void* data,
                           int timeout) {
  if (!data || size <= 0 || cyclic_thread_owner == this) {
    return -1;
  }

  int retries = 3;
  int result = -1;

  while (retries-- > 0) {
    {
      std::lock_guard<std::mutex> mailbox_lock(mailbox_mutex_);
      if (!soem_->sdo_available || slave == 0 ||
          slave > soem_->ctx.slavecount) return -1;
      std::unique_lock<std::mutex> rt_lock(rt_context_mutex_);
      const auto& entry = soem_->ctx.slavelist[slave];
      if (soem_->recovery_pending || entry.islost ||
          entry.mbxhandlerstate == ECT_MBXH_LOST) return -1;
      if (entry.mbxhandlerstate == ECT_MBXH_CYCLIC) rt_lock.unlock();
      result = ecx_SDOwrite(&soem_->ctx, slave, index, subindex, FALSE, size,
                            data, timeout);
      if (result > 0) break;
    }
    osal_usleep(10000);
  }

  return result;
}

SdkError EtherCATComm::SendRxPDO(uint16 slave, uint16 pdo_index,
                                 uint32 data_size, uint8* data) {
  (void)pdo_index;
  if (!data || data_size <= 0 || slave <= 0 ||
      slave > soem_->ctx.slavecount) {
    return SdkError::INVALID_ARGUMENT;
  }

  if (soem_->ctx.slavelist[slave].Obytes < data_size ||
      data_size > sizeof(rxpdo_buffer_)) {
    return SdkError::CONFIG_ERROR;
  }

  std::lock_guard<std::mutex> lock(rt_context_mutex_);
  if (rxpdo_buffers_.size() <= slave) {
    rxpdo_buffers_.resize(static_cast<size_t>(soem_->ctx.slavecount) + 1,
                          std::vector<uint8_t>(sizeof(rxpdo_buffer_), 0));
    rxpdo_sizes_.resize(static_cast<size_t>(soem_->ctx.slavecount) + 1, 0);
  }

  memcpy(rxpdo_buffers_[slave].data(), data, data_size);
  rxpdo_sizes_[slave] = data_size;

  if (slave == 1) {
    memcpy(rxpdo_buffer_, data, data_size);
    rxpdo_size_ = data_size;
  }

  return SdkError::OK;
}

uint8_t* EtherCATComm::ReadTxPDO(uint16 slave) {
  if (slave > 0 && slave <= soem_->ctx.slavecount) {
    return soem_->ctx.slavelist[slave].inputs;
  }
  return nullptr;
}

void EtherCATComm::Ecatthread() {
  cyclic_thread_owner = this;
  ec_timet ts;
  int ht;
  static int64_t toff = 0;

  while (!mappingdone_) {
    osal_usleep(500);
  }

  osal_get_monotonic_time(&ts);
  ht = (ts.tv_nsec / 1000000) + 1;
  ts.tv_nsec = ht * 1000000;

  {
    std::lock_guard<std::mutex> lock(rt_context_mutex_);
    for (const auto& hand : hands_) {
      int si = hand.slave_index;
      if (soem_->ctx.slavelist[si].outputs == nullptr) continue;
      size_t size =
          si < static_cast<int>(rxpdo_sizes_.size()) ? rxpdo_sizes_[si] : 0;
      if (size == 0) continue;
      size_t copy_size = (std::min)(
          size, static_cast<size_t>(soem_->ctx.slavelist[si].Obytes));
      memcpy(soem_->ctx.slavelist[si].outputs, rxpdo_buffers_[si].data(),
             copy_size);
    }
    ecx_send_processdata(&soem_->ctx);
  }

  while (!stop_threads_) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    if (dorun_ > 0) {
      cycle_++;

      // Receive process data
      struct FeedbackFrame {
        uint16_t slave;
        std::vector<uint8_t> bytes;
        bool state_known;
        HandRuntimeState state;
      };
      std::vector<FeedbackFrame> pdo_copies;

      {
        std::lock_guard<std::mutex> lock(rt_context_mutex_);
        wkc_ = ecx_receive_processdata(&soem_->ctx, EC_TIMEOUTRET);
        if (wkc_ != expectedWKC_) {
          dowkccheck_++;
        } else {
          dowkccheck_ = 0;
        }
        if (inOP_) ecx_mbxhandler(&soem_->ctx, 0, kMailboxWorkLimit);

        const auto now = std::chrono::steady_clock::now();
        // Allow up to three polling rounds, accounting for round-robin sampling.
        const auto max_age =
            std::chrono::microseconds(3 * kRuntimeStatePollUs * hands_.size());
        const bool valid_pdo =
            wkc_ >= expectedWKC_ && inOP_ && !firmware_reset_pending_;
        if (!valid_pdo) soem_->runtime_samples.clear();
        for (const auto& hand : hands_) {
          const auto slave = hand.slave_index;
          const auto sample = soem_->runtime_samples.find(slave);
          FeedbackFrame frame{slave, {}, false, HandRuntimeState::INITIALIZED};
          if (sample != soem_->runtime_samples.end() &&
              now - sample->second.received_at <= max_age) {
            frame.state_known = true;
            frame.state = sample->second.state;
          }
          const uint8_t* inputs = soem_->ctx.slavelist[slave].inputs;
          const size_t size = soem_->ctx.slavelist[slave].Ibytes;
          if (valid_pdo && inputs && size != 0) {
            frame.bytes.assign(inputs, inputs + size);
          }
          pdo_copies.push_back(std::move(frame));
        }
      }

      // Call callbacks outside the lock.
      for (const auto& frame : pdo_copies) {
        ParseAndNotify(frame.bytes.data(), frame.bytes.size(), frame.slave,
                       frame.state_known ? &frame.state : nullptr);
      }

      {
        std::lock_guard<std::mutex> lock(rt_context_mutex_);
        for (const auto& hand : hands_) {
          int si = hand.slave_index;
          if (soem_->ctx.slavelist[si].outputs == nullptr) continue;
          size_t size =
              si < static_cast<int>(rxpdo_sizes_.size()) ? rxpdo_sizes_[si] : 0;
          if (size == 0) continue;
          size_t copy_size = (std::min)(
              size, static_cast<size_t>(soem_->ctx.slavelist[si].Obytes));
          memcpy(soem_->ctx.slavelist[si].outputs, rxpdo_buffers_[si].data(),
                 copy_size);
        }
        ecx_send_processdata(&soem_->ctx);
      }
    }
  }
}

void EtherCATComm::Ecatcheck() {
  int slaveix;
  size_t next_hand = 0;
  while (!stop_threads_) {
    osal_usleep(kRuntimeStatePollUs);
    if (stop_threads_) break;

    if (inOP_) {
      std::unique_lock<std::mutex> mailbox_lock(mailbox_mutex_, std::defer_lock);
      std::unique_lock<std::mutex> lock(rt_context_mutex_, std::try_to_lock);
      if (!lock.owns_lock() || firmware_reset_pending_) continue;

      auto& group = soem_->ctx.grouplist[currentgroup_];
      const bool needs_recovery = dowkccheck_ > 2 || group.docheckstate;
      if (needs_recovery) {
        soem_->recovery_pending = true;
        soem_->runtime_samples.clear();
        ecx_readstate(&soem_->ctx);
        for (uint16_t si = 1; si <= soem_->ctx.slavecount; ++si) {
          auto& slave = soem_->ctx.slavelist[si];
          if (slave.group != currentgroup_ || slave.state != EC_STATE_NONE ||
              slave.islost) continue;
          ecx_statecheck(&soem_->ctx, si, EC_STATE_OPERATIONAL, EC_TIMEOUTRET);
          if (slave.state == EC_STATE_NONE) {
            slave.islost = TRUE;
            is_connected_ = false;
            if (slave.Ibytes) memset(slave.inputs, 0, slave.Ibytes);
          }
        }
      }

      // Wait for an in-flight SDO with the PDO lock released. The pending
      // flag prevents new SDO transactions until recovery takes both locks.
      lock.unlock();
      if (needs_recovery) {
        mailbox_lock.lock();
        lock.lock();
        soem_->recovery_pending = false;
      } else {
        if (!mailbox_lock.try_lock() || !lock.try_lock()) continue;
      }
      if (!soem_->sdo_available) continue;
      if (stop_threads_ || !inOP_ || firmware_reset_pending_) continue;
      if (!needs_recovery) {
        if (!is_connected_ || wkc_ < expectedWKC_ || hands_.empty()) continue;
        const auto slave = hands_[next_hand % hands_.size()].slave_index;
        next_hand = (next_hand + 1) % hands_.size();
        const auto mode = soem_->ctx.slavelist[slave].mbxhandlerstate;
        if (mode == ECT_MBXH_LOST) {
          soem_->runtime_samples.erase(slave);
          continue;
        }
        const bool cyclic = mode == ECT_MBXH_CYCLIC;
        if (cyclic) lock.unlock();
        uint8_t value = 0;
        int size = sizeof(value);
        const auto started = std::chrono::steady_clock::now();
        // Single attempt. SOEM applies its own timeout to mailbox transmission.
        const int wkc = ecx_SDOread(&soem_->ctx, slave, kSdoRuntimeState, 0,
                                   FALSE, &size, &value,
                                   cyclic ? kCyclicRuntimeStateReceiveTimeoutUs
                                          : kRuntimeStateReceiveTimeoutUs);
        const auto finished = std::chrono::steady_clock::now();
        const bool valid = wkc > 0 && size == sizeof(value) &&
                           value <= static_cast<uint8_t>(
                                        HandRuntimeState::FIRMWARE_UPGRADE);
        if (cyclic) lock.lock();
        if (valid && wkc_ >= expectedWKC_) {
          soem_->runtime_samples[slave] = {
              static_cast<HandRuntimeState>(value), finished};
        } else {
          soem_->runtime_samples.erase(slave);
        }
        lock.unlock();
        mailbox_lock.unlock();
        const auto elapsed_us =
            std::chrono::duration_cast<std::chrono::microseconds>(
                finished - started).count();
        GHAND_LOG_DEBUG("EtherCAT runtime state slave=" << slave
                        << " wkc=" << wkc << " state="
                        << (valid ? static_cast<int>(value) : -1)
                        << " sdo_us=" << elapsed_us);
        continue;
      }

      group.docheckstate = FALSE;
      for (slaveix = 1; slaveix <= soem_->ctx.slavecount; slaveix++) {
        const auto slave_index = static_cast<uint16_t>(slaveix);
        ec_slavet* slave = &soem_->ctx.slavelist[slave_index];
        if (slave->islost && slave->mbxhandlerstate == ECT_MBXH_CYCLIC) {
          slave->mbxhandlerstate = ECT_MBXH_LOST;
        }

        if ((slave->group == currentgroup_) &&
            (slave->state != EC_STATE_OPERATIONAL)) {
          soem_->ctx.grouplist[currentgroup_].docheckstate = TRUE;
          if (slave->state == (EC_STATE_SAFE_OP + EC_STATE_ERROR)) {
            slave->state = (EC_STATE_SAFE_OP + EC_STATE_ACK);
            ecx_writestate(&soem_->ctx, slave_index);
          } else if (slave->state == EC_STATE_SAFE_OP) {
            slave->state = EC_STATE_OPERATIONAL;
            if (slave->mbxhandlerstate == ECT_MBXH_LOST)
              slave->mbxhandlerstate = ECT_MBXH_CYCLIC;
            ecx_writestate(&soem_->ctx, slave_index);
          } else if (slave->state > EC_STATE_NONE) {
            if (ecx_reconfig_slave(&soem_->ctx, slave_index, kEcTimeoutMon) >=
                EC_STATE_PRE_OP) {
              slave->islost = FALSE;
            }
          }
        }
        if (slave->islost) {
          if (slave->state <= EC_STATE_INIT) {
            if (ecx_recover_slave(&soem_->ctx, slave_index, kEcTimeoutMon)) {
              slave->islost = FALSE;
              is_connected_ = true;
            }
          } else {
            slave->islost = FALSE;
            is_connected_ = true;
          }
        }
        if (slave->state == EC_STATE_OPERATIONAL && !slave->islost &&
            slave->mbxhandlerstate == ECT_MBXH_LOST) {
          slave->mbxhandlerstate = ECT_MBXH_CYCLIC;
        }
      }
      dowkccheck_ = 0;
    }
  }
}

bool EtherCATComm::InputBin(const char* fname, int* length) {
  FilePtr fp;
  int cc = 0, c;

#ifdef _WIN32
  FILE* raw_file = nullptr;
  errno_t err = fopen_s(&raw_file, fname, "rb");
  if (err != 0 || raw_file == nullptr) return false;
  fp.reset(raw_file);
#else
  fp.reset(fopen(fname, "rb"));
  if (fp == nullptr) return false;
#endif

  while (((c = fgetc(fp.get())) != EOF) &&
         (cc < static_cast<int>(kFirmwareBufferSize))) {
    file_buffer_[cc++] = static_cast<uint8_t>(c);
  }

  *length = cc;
  return true;
}

FirmwareUpdateError EtherCATComm::CompleteFirmwareResetHandshake(
    uint16_t slave) {
  const uint16_t target_states[] = {
      EC_STATE_INIT,
      EC_STATE_PRE_OP,
      EC_STATE_SAFE_OP,
  };
  for (uint16_t target_state : target_states) {
    soem_->ctx.slavelist[slave].state = target_state;
    ecx_writestate(&soem_->ctx, slave);
    if (ecx_statecheck(&soem_->ctx, slave, target_state,
                       EC_TIMEOUTSTATE * 10) != target_state) {
      GHAND_LOG_ERROR(
          "Failed to switch communication state after firmware FOE transfer");
      return FirmwareUpdateError::SWITCH_COMM_STATE_FAILED;
    }
  }

  dorun_ = 1;
  soem_->ctx.slavelist[slave].state = EC_STATE_OPERATIONAL;
  ecx_writestate(&soem_->ctx, slave);
  if (!StartThreads()) {
    return FirmwareUpdateError::SWITCH_COMM_STATE_FAILED;
  }
  if (ecx_statecheck(&soem_->ctx, slave, EC_STATE_OPERATIONAL,
                     EC_TIMEOUTSTATE * 10) != EC_STATE_OPERATIONAL) {
    StopThreads();
    GHAND_LOG_ERROR(
        "Failed to switch communication state after firmware FOE transfer");
    return FirmwareUpdateError::SWITCH_COMM_STATE_FAILED;
  }
  {
    std::lock_guard<std::mutex> mailbox_lock(mailbox_mutex_);
    std::lock_guard<std::mutex> rt_lock(rt_context_mutex_);
    if (soem_->ctx.slavelist[slave].mbx_proto & ECT_MBXPROT_COE) {
      ecx_slavembxcyclic(&soem_->ctx, slave);
    }
    inOP_ = 1;
    soem_->sdo_available = true;
  }

  const auto reset_ready_deadline =
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(kFirmwareResetReadyTimeoutMs);
  bool reset_ready = false;
  while (std::chrono::steady_clock::now() < reset_ready_deadline) {
    std::uint8_t command = 0x5B;
    int size = sizeof(command);
    if (SDOWrite(slave, kSdoFirmwareUpdate, 0x01, size, &command,
                 EC_TIMEOUTRXM) <= 0) {
      std::this_thread::sleep_for(
          std::chrono::milliseconds(kFirmwareMailboxPollMs));
      continue;
    }

    bool reset_check_busy = false;
    while (std::chrono::steady_clock::now() < reset_ready_deadline) {
      std::uint8_t state = 0xFF;
      size = sizeof(state);
      const int state_read = SDORead(slave, kSdoFirmwareUpdate, 0x02, &size,
                                     &state, EC_TIMEOUTRXM);
      if (state_read > 0 && size == sizeof(state)) {
        std::uint8_t result = 0;
        size = sizeof(result);
        const int result_read = SDORead(slave, kSdoFirmwareUpdate, 0x03, &size,
                                        &result, EC_TIMEOUTRXM);
        if (result_read > 0 && size == sizeof(result) && state == 0 &&
            result != 0) {
          if (result == 1) {
            GHAND_LOG_INFO(
                "Firmware reset readiness confirmed (0x5B: State=0, Result=1)");
            reset_ready = true;
            break;
          }
          if (result == 2) {
            reset_check_busy = true;
            break;
          }
          GHAND_LOG_ERROR(
              "Firmware reset readiness check returned invalid "
              "result "
              << static_cast<int>(result));
          return FirmwareUpdateError::FIRMWARE_RESET_FAILED;
        }
      }
      std::this_thread::sleep_for(
          std::chrono::milliseconds(kFirmwareMailboxPollMs));
    }

    if (reset_ready) break;
    if (reset_check_busy) {
      std::this_thread::sleep_for(
          std::chrono::milliseconds(kFirmwareResetReadyPollMs));
    }
  }

  if (!reset_ready) {
    GHAND_LOG_ERROR("Timed out waiting for firmware distribution to finish");
    return FirmwareUpdateError::NOT_RESETTABLE;
  }

  firmware_reset_pending_ = true;
  struct ResetGuard {
    std::atomic<bool>& pending;
    ~ResetGuard() { pending = false; }
  } reset_guard{firmware_reset_pending_};

  std::uint8_t command = 0x5C;
  int size = sizeof(command);
  const int reset_write =
      SDOWrite(slave, kSdoFirmwareUpdate, 0x01, size, &command, EC_TIMEOUTRXM);
  if (reset_write <= 0) {
    GHAND_LOG_ERROR(
        "Firmware reset command 0x5C write failed (WKC=" << reset_write << ")");
    return FirmwareUpdateError::FIRMWARE_RESET_FAILED;
  }
  GHAND_LOG_INFO(
      "Firmware reset command 0x5C acknowledged; waiting 200 ms for MCU reset");
  std::this_thread::sleep_for(std::chrono::milliseconds(kFirmwareResetDelayMs));
  return FirmwareUpdateError::SUCCESS;
}

void EtherCATComm::LogSoemErrors(const char* phase) {
  std::lock_guard<std::mutex> mailbox_lock(mailbox_mutex_);
  std::lock_guard<std::mutex> lock(rt_context_mutex_);
  ec_errort error{};
  bool found = false;
  while (ecx_poperror(&soem_->ctx, &error)) {
    found = true;
    GHAND_LOG_ERROR("SOEM error phase=" << phase << " slave=" << error.Slave
                    << " type=" << static_cast<int>(error.Etype)
                    << " code=0x" << std::hex
                    << static_cast<uint32_t>(error.AbortCode) << std::dec
                    << " detail=" << ecx_err2string(error));
  }
  if (!found) GHAND_LOG_DEBUG("SOEM error queue empty phase=" << phase);
}

FirmwareUpdateError EtherCATComm::BootUpdate(
    const std::string& file_path, std::function<void(int)> progress_callback) {
  if (cyclic_thread_owner == this) return FirmwareUpdateError::NOT_SUPPORTED;
  auto hands = GetConnectedHands();
  if (hands.size() != 1 || hands.front().slave_index != 1)
    return FirmwareUpdateError::NOT_SUPPORTED;

  // Pre-check: write 0x5A to kSdoFirmwareUpdate:0x01
  std::uint8_t command = 0x5A;
  std::uint8_t state = 0xFF;
  int size = sizeof(std::uint8_t);
  std::uint8_t result = 0xFF;
  int ret =
      SDOWrite(1, kSdoFirmwareUpdate, 0x01, size, &command, EC_TIMEOUTRXM);
  const auto prepare_deadline =
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(kFirmwarePrepareTimeoutMs);
  bool authorized = false;
  while (ret > 0 && std::chrono::steady_clock::now() < prepare_deadline) {
    size = sizeof(state);
    const int state_read =
        SDORead(1, kSdoFirmwareUpdate, 0x02, &size, &state, EC_TIMEOUTRXM);
    size = sizeof(result);
    const int result_read =
        SDORead(1, kSdoFirmwareUpdate, 0x03, &size, &result, EC_TIMEOUTRXM);
    if (state_read > 0 && result_read > 0 && state == 0 && result != 0) {
      authorized = result == 1;
      break;
    }
    std::this_thread::sleep_for(
        std::chrono::milliseconds(kFirmwareMailboxPollMs));
  }
  if (!authorized) {
    GHAND_LOG_ERROR("Firmware authorization command=0x5A write_wkc=" << ret
                    << " (State/Result may retain initial 255 when unread)");
    GHAND_LOG_ERROR("Firmware FoE authorization failed or timed out (State="
                    << static_cast<int>(state)
                    << ", Result=" << static_cast<int>(result) << ")");
    LogSoemErrors("firmware_authorization");
    return FirmwareUpdateError::PREPARE_COMMAND_FAILED;
  }

  int filesize = 0;
  const uint16_t slave = 1;
  // Normal communication stays unavailable until the post-update reconnect.
  {
    std::lock_guard<std::mutex> lock(mailbox_mutex_);
    soem_->sdo_available = false;
    inOP_ = 0;
  }
  StopThreads();
  is_connected_ = false;
  soem_->ctx.slavelist[0].state = EC_STATE_SAFE_OP;
  ecx_writestate(&soem_->ctx, 0);
  ecx_statecheck(&soem_->ctx, 0, EC_STATE_SAFE_OP, EC_TIMEOUTSTATE);

  soem_->ctx.slavelist[0].state = EC_STATE_PRE_OP;
  ecx_writestate(&soem_->ctx, 0);
  ecx_statecheck(&soem_->ctx, 0, EC_STATE_PRE_OP, EC_TIMEOUTSTATE);

  soem_->ctx.slavelist[0].state = EC_STATE_INIT;
  ecx_writestate(&soem_->ctx, 0);
  ecx_statecheck(&soem_->ctx, 0, EC_STATE_INIT, EC_TIMEOUTSTATE);

  auto& entry = soem_->ctx.slavelist[slave];
  if (entry.coembxinfull) {
    ecx_dropmbx(&soem_->ctx, reinterpret_cast<ec_mbxbuft*>(entry.coembxin));
    entry.coembxinfull = FALSE;
  }
  entry.coembxin = nullptr;
  entry.mbxhandlerstate = ECT_MBXH_NONE;

  soem_->ctx.slavelist[slave].state = EC_STATE_BOOT;
  ecx_writestate(&soem_->ctx, slave);

  if (ecx_statecheck(&soem_->ctx, slave, EC_STATE_BOOT, EC_TIMEOUTSTATE * 10) ==
      EC_STATE_BOOT) {
    if (InputBin(file_path.c_str(), &filesize)) {
      char file_name[] = "ECATFW__firmware";
      LogSoemErrors("before_foe_transfer_existing_errors");
      int update_result;
      {
        struct ClearFoeSession {
          EtherCATComm& comm;
          ~ClearFoeSession() {
            comm.soem_->ctx.FOEhook = nullptr;
            foe_instance_ = nullptr;
            comm.progress_callback_ = nullptr;
          }
        } clear_foe_session{*this};

        progress_callback_ = std::move(progress_callback);
        foe_last_packet_ = -1;
        soem_->ctx.FOEhook = &EtherCATComm::FoeProgressHook;
        foe_instance_ = this;
        update_result = ecx_FOEwrite(&soem_->ctx, slave, file_name, 0, filesize,
                                     file_buffer_, EC_TIMEOUTSTATE * 1000);
      }
      if (update_result <= 0) {
        GHAND_LOG_ERROR("Firmware FoE transfer failed slave=" << slave
                        << " file=" << file_path << " bytes=" << filesize
                        << " return=" << update_result
                        << " last_hook_packet=" << foe_last_packet_
                        << " (-1 means no progress hook observed)"
                        << " mailbox_write_bytes="
                        << soem_->ctx.slavelist[slave].mbx_l);
        LogSoemErrors("foe_transfer_failed");
      }

      FirmwareUpdateError reset_handshake_result =
          FirmwareUpdateError::FOE_TRANSFER_FAILED;
      if (update_result > 0) {
        reset_handshake_result = CompleteFirmwareResetHandshake(slave);
      }

      GHAND_LOG_DEBUG("Releasing device lock after firmware update (result: "
                      << update_result << ")");
      device_lock_.Release();

      if (update_result > 0) {
        if (reset_handshake_result != FirmwareUpdateError::SUCCESS) {
          return reset_handshake_result;
        }
        return FirmwareUpdateError::SUCCESS;
      }
      return FirmwareUpdateError::FOE_TRANSFER_FAILED;
    } else {
      GHAND_LOG_DEBUG("Releasing device lock after firmware file read failure");
      device_lock_.Release();
      return FirmwareUpdateError::FOE_TRANSFER_FAILED;
    }
  } else {
    GHAND_LOG_DEBUG(
        "Releasing device lock after BOOT state transition failure");
    device_lock_.Release();
    return FirmwareUpdateError::ENTER_BOOT_MODE_FAILED;
  }
}

int EtherCATComm::FoeProgressHook(uint16_t slave, int packetnumber,
                                 int totalsize) {
  EtherCATComm* instance = foe_instance_;
  if (!instance || packetnumber == instance->foe_last_packet_) return 0;
  instance->foe_last_packet_ = packetnumber;

  const auto& context = instance->soem_->ctx;
  if (slave == 0 || slave > context.slavecount) return 0;
  int maxdata = context.slavelist[slave].mbx_l - 12;
  if (maxdata <= 0) return 0;

  int sent_data = packetnumber * maxdata;
  if (sent_data > totalsize) {
    sent_data = totalsize;
  }

  int percentage = 0;
  if (totalsize > 0) {
    percentage = sent_data * 100 / totalsize;
  }

  fflush(stdout);
  if (instance->progress_callback_) {
    instance->progress_callback_(percentage);
  }
  return 0;
}

// IComm business interface implementation

void EtherCATComm::SetJointsCallback(JointsCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  joints_callback_ = cb;
}

void EtherCATComm::SetHandDataCallback(HandStateCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  hand_state_callback_ = cb;
}

void EtherCATComm::SetTactileDataCallback(TactileDataCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  tactile_callback_ = cb;
}

DeviceInfo EtherCATComm::GetDeviceInfo(uint16_t slave) {
  DeviceInfo info;
  uint8_t bytes[255] = {};
  int size = sizeof(bytes);
  if (SDORead(slave, kSdoDeviceName, 0, &size, bytes, EC_TIMEOUTRXM) > 0) {
    info.device_name = ByteArrayString(bytes, size);
  }
  size = 19;
  if (SDORead(slave, kSdoSerialNumber, 0, &size, bytes, EC_TIMEOUTRXM) > 0) {
    info.serial_number = ParseAsciiSerialNumber(bytes, size);
  }
  info.software_version = ReadFirmwareVersion(slave, 1);
  if (UsesLite1Layout(config_)) {
    info.position_sensor_version = "N/A";
  } else {
    info.position_sensor_version = ReadFirmwareVersion(slave, 2);
  }
  info.tactile_sensor_version = ReadFirmwareVersion(slave, 3);
  info.motor_driver_version = ReadFirmwareVersion(slave, 4);
  info.firmware_package_version = ReadFirmwareVersion(slave, 5);
  if (!UsesLite1Layout(config_)) {
    info.thumb_tactile_sensor_version = ReadFirmwareVersion(slave, 6);
    info.finger_tactile_sensor_version = ReadFirmwareVersion(slave, 7);
  }
  return info;
}

HandType EtherCATComm::GetHandType(uint16_t slave) {
  std::uint8_t value = 0;
  int size = sizeof(value);
  int result = SDORead(slave, kSdoHandType, 0x00, &size, &value, EC_TIMEOUTRXM);

  if (result == 1) {
    switch (value) {
      case 1:
        return HandType::LEFT_HAND;
      case 2:
        return HandType::RIGHT_HAND;
      default:
        return HandType::NONE;
    }
  }
  return HandType::NONE;
}

SdkError EtherCATComm::MoveJoints(uint16_t slave,
                                  const std::vector<JointCommand>& joints,
                                  HandControlMode mode) {
  if (slave == 0) {
    auto ids = TargetSlaves(0);
    if (ids.empty()) return SdkError::NOT_CONNECTED;
    SdkError first_error = SdkError::OK;
    for (uint16_t id : ids) {
      const SdkError error = MoveJoints(id, joints, mode);
      if (error != SdkError::OK && first_error == SdkError::OK) {
        first_error = error;
      }
    }
    return first_error;
  }
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (TargetSlaves(slave).empty()) return SdkError::INVALID_ARGUMENT;
  if (joints.empty()) return SdkError::INVALID_ARGUMENT;
  std::lock_guard<std::mutex> lock(command_mutex_);
  auto commands = joint_commands_[slave];
  for (auto joint : joints) {
    if (!config_.joint_limits.count(joint.id))
      return SdkError::INVALID_ARGUMENT;
    commands[joint.id] = joint;
  }
  auto bytes = EncodeEthercatCommand(config_, mode, true, commands);
  const SdkError error =
      SendRxPDO(slave, ECT_SDO_RXPDOASSIGN, static_cast<uint32_t>(bytes.size()),
                bytes.data());
  if (error != SdkError::OK) return error;
  joint_commands_[slave] = std::move(commands);
  hand_modes_[slave] = mode;
  return SdkError::OK;
}

SdkError EtherCATComm::Stop(uint16_t slave) {
  if (slave == 0) {
    auto ids = TargetSlaves(0);
    if (ids.empty()) return SdkError::NOT_CONNECTED;
    SdkError first_error = SdkError::OK;
    for (uint16_t id : ids) {
      const SdkError error = Stop(id);
      if (error != SdkError::OK && first_error == SdkError::OK) {
        first_error = error;
      }
    }
    return first_error;
  }
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (TargetSlaves(slave).empty()) return SdkError::INVALID_ARGUMENT;
  std::lock_guard<std::mutex> lock(command_mutex_);
  for (JointId id : ControlledJoints(config_)) {
    auto& joint = joint_commands_[slave][id];
    joint.control_state = JointControlState::STOPPED;
  }
  auto bytes = EncodeEthercatCommand(config_, hand_modes_[slave], true,
                                     joint_commands_[slave]);
  return SendRxPDO(slave, ECT_SDO_RXPDOASSIGN,
                   static_cast<uint32_t>(bytes.size()), bytes.data());
}

SdkError EtherCATComm::DisableHand(uint16_t slave) {
  if (slave == 0) {
    auto ids = TargetSlaves(0);
    if (ids.empty()) return SdkError::NOT_CONNECTED;
    SdkError first_error = SdkError::OK;
    for (uint16_t id : ids) {
      const SdkError error = DisableHand(id);
      if (error != SdkError::OK && first_error == SdkError::OK) {
        first_error = error;
      }
    }
    return first_error;
  }
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (TargetSlaves(slave).empty()) return SdkError::INVALID_ARGUMENT;
  std::lock_guard<std::mutex> lock(command_mutex_);
  auto bytes = EncodeEthercatCommand(config_, hand_modes_[slave], false,
                                     joint_commands_[slave]);
  return SendRxPDO(slave, ECT_SDO_RXPDOASSIGN,
                   static_cast<uint32_t>(bytes.size()), bytes.data());
}

SdkError EtherCATComm::ClearFault(uint16_t slave) {
  if (slave == 0) {
    auto ids = TargetSlaves(0);
    if (ids.empty()) return SdkError::NOT_CONNECTED;
    SdkError first_error = SdkError::OK;
    for (uint16_t id : ids) {
      const SdkError error = ClearFault(id);
      if (error != SdkError::OK && first_error == SdkError::OK) {
        first_error = error;
      }
    }
    return first_error;
  }
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (TargetSlaves(slave).empty()) return SdkError::INVALID_ARGUMENT;
  return ExecuteSdoCommand(slave, kSdoFaultClear, 1);
}

SdkError EtherCATComm::OpenTactile(uint16_t slave) {
  if (slave == 0) {
    auto ids = TargetSlaves(0);
    if (ids.empty()) return SdkError::NOT_CONNECTED;
    SdkError first_error = SdkError::OK;
    for (uint16_t id : ids) {
      const SdkError error = OpenTactile(id);
      if (error != SdkError::OK && first_error == SdkError::OK) {
        first_error = error;
      }
    }
    return first_error;
  }
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (TargetSlaves(slave).empty()) return SdkError::INVALID_ARGUMENT;
  return ExecuteSdoCommand(slave, kSdoTactileControl, 1);
}

SdkError EtherCATComm::CloseTactile(uint16_t slave) {
  if (slave == 0) {
    auto ids = TargetSlaves(0);
    if (ids.empty()) return SdkError::NOT_CONNECTED;
    SdkError first_error = SdkError::OK;
    for (uint16_t id : ids) {
      const SdkError error = CloseTactile(id);
      if (error != SdkError::OK && first_error == SdkError::OK) {
        first_error = error;
      }
    }
    return first_error;
  }
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (TargetSlaves(slave).empty()) return SdkError::INVALID_ARGUMENT;
  return ExecuteSdoCommand(slave, kSdoTactileControl, 2);
}

SdkError EtherCATComm::ZeroTactile(uint16_t slave) {
  if (slave == 0) {
    auto ids = TargetSlaves(0);
    if (ids.empty()) return SdkError::NOT_CONNECTED;
    SdkError first_error = SdkError::OK;
    for (uint16_t id : ids) {
      const SdkError error = ZeroTactile(id);
      if (error != SdkError::OK && first_error == SdkError::OK) {
        first_error = error;
      }
    }
    return first_error;
  }
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (TargetSlaves(slave).empty()) return SdkError::INVALID_ARGUMENT;
  return ExecuteSdoCommand(slave, kSdoTactileControl, 4);
}

// PDO parsing helper functions
namespace {

std::vector<float> ParseResultantForce(const uint8_t* data) {
  return {static_cast<float>(static_cast<int8_t>(data[0])) / 10.0f,
          static_cast<float>(static_cast<int8_t>(data[2])) / 10.0f,
          static_cast<float>(data[4]) / 10.0f};
}

std::vector<float> ParseSampleForces(const uint8_t* data, int sensor_count) {
  std::vector<float> forces;
  forces.reserve(sensor_count * 3);

  if (data != nullptr && sensor_count > 0) {
    for (int i = 0; i < sensor_count; i++) {
      forces.push_back(static_cast<float>(static_cast<int8_t>(data[i * 3])) *
                       0.1f);
      forces.push_back(
          static_cast<float>(static_cast<int8_t>(data[i * 3 + 1])) * 0.1f);
      forces.push_back(
          static_cast<float>(static_cast<uint8_t>(data[i * 3 + 2])) * 0.1f);
    }
  }

  return forces;
}

}  // anonymous namespace

void EtherCATComm::ParseHandAndJoints(const uint8_t* data, size_t size,
                                      size_t* offset,
                                      std::vector<JointData>* parsed_joints,
                                      HandData* parsed_temperature) const {
  *parsed_temperature = HandData{};
  if (config_.joint_command_format == JointCommandFormat::UNSPECIFIED ||
      *offset + HandHeaderSize(config_) > size) return;
  const auto& format = config_.hand_feedback_format;

  uint16_t hand_state;
  int16_t temperature;

  memcpy(&hand_state, data + *offset, sizeof(hand_state));
  *offset += sizeof(hand_state);

  memcpy(parsed_temperature->error_warn.data(), data + *offset,
         format.warning_bytes);
  *offset += format.warning_bytes;

  memcpy(parsed_temperature->error_fault.data(), data + *offset,
         format.fault_bytes);
  *offset += format.fault_bytes;

  memcpy(parsed_temperature->error_critical.data(), data + *offset,
         format.critical_bytes);
  *offset += format.critical_bytes;

  memcpy(&temperature, data + *offset, sizeof(temperature));
  *offset += sizeof(temperature);

  parsed_temperature->joints_state = static_cast<HandControlState>(hand_state);
  parsed_temperature->temperature = temperature;

  parsed_joints->reserve(config_.valid_joints.size());
  for (const auto& joint_id : config_.valid_joints) {
    if (*offset + 10 > size) break;
    uint8_t joint_state, joint_error, joint_mode;
    int16_t joint_angle, joint_velocity, joint_current;

    memcpy(&joint_state, data + *offset, sizeof(joint_state));
    *offset += sizeof(joint_state);

    memcpy(&joint_error, data + *offset, sizeof(joint_error));
    *offset += sizeof(joint_error);

    memcpy(&joint_mode, data + *offset, sizeof(joint_mode));
    *offset += sizeof(joint_mode);

    *offset += sizeof(uint8_t);  // Reserved feedback byte.

    memcpy(&joint_angle, data + *offset, sizeof(joint_angle));
    *offset += sizeof(joint_angle);

    memcpy(&joint_velocity, data + *offset, sizeof(joint_velocity));
    *offset += sizeof(joint_velocity);

    memcpy(&joint_current, data + *offset, sizeof(joint_current));
    *offset += sizeof(joint_current);

    JointData joint;
    joint.id = joint_id;
    joint.state = static_cast<JointState>(joint_state);
    joint.error = static_cast<JointErrorCode>(joint_error);
    joint.control_mode = static_cast<JointControlMode>(joint_mode & 0x0F);
    joint.loop_type = static_cast<JointLoopType>(joint_mode >> 4);
    joint.angle = static_cast<float>(joint_angle) / 10.0f;
    joint.velocity = joint_velocity;
    joint.current = joint_current;
    parsed_joints->push_back(joint);
  }
}

std::map<TactileSensorId, TactileData> EtherCATComm::ParseTactileData(
    const uint8_t* data, size_t size, size_t* offset) const {
  std::map<TactileSensorId, TactileData> tactile_data;
  uint8_t sensor_state = 0;

  if (*offset + 2 <= size) {
    sensor_state = data[*offset];
    *offset += 2;
  }

  for (size_t i = 0; i < config_.tactile_regions.size(); ++i) {
    const auto& rc = config_.tactile_regions[i];
    TactileData region;
    region.state = (sensor_state & (1 << i)) != 0;

    if (*offset + 6 <= size) {
      region.resultant_force = ParseResultantForce(data + *offset);
      *offset += 6;
    }

    int count = rc.sensor_count;
    int sample_size = count * 3;
    if (count > 0 && *offset + sample_size <= size) {
      region.distributed_force = ParseSampleForces(data + *offset, count);
      *offset += sample_size;
    }

    tactile_data.emplace(static_cast<TactileSensorId>(i), std::move(region));
  }

  return tactile_data;
}

void EtherCATComm::ParseAndNotify(const uint8_t* data, size_t size,
                                  uint16_t slave,
                                  const HandRuntimeState* machine) {
  JointsCallback joints_cb;
  HandStateCallback hand_state_cb;
  TactileDataCallback tactile_cb;
  {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    joints_cb = joints_callback_;
    hand_state_cb = hand_state_callback_;
    tactile_cb = tactile_callback_;
  }

  const bool valid_pdo =
      data && size != 0 && size == EthercatTxpdoSize(config_);
  // Fail-open: only an explicitly observed self-test suppresses feedback.
  // A null machine (state unreadable/expired) must not drop valid PDO data.
  const bool read_feedback = valid_pdo &&
      (!machine || *machine != HandRuntimeState::POWER_ON_SELF_TEST);
  size_t offset = 0;
  std::vector<JointData> parsed_joints;
  HandData parsed_temperature;
  if (read_feedback) {
    ParseHandAndJoints(data, size, &offset, &parsed_joints, &parsed_temperature);
  }

  if (hand_state_cb) {
    InvokeCallback("EtherCAT", "hand-state", hand_state_cb, slave,
                   read_feedback ? &parsed_temperature : nullptr,
                   valid_pdo ? machine : nullptr);
  }

  if (!read_feedback) return;

  if (joints_cb) {
    InvokeCallback("EtherCAT", "joints", joints_cb, slave, parsed_joints);
  }

  if (config_.has_tactile && offset < size) {
    std::map<TactileSensorId, TactileData> tactile_data =
        ParseTactileData(data, size, &offset);
    if (tactile_cb) {
      InvokeCallback("EtherCAT", "tactile", tactile_cb, slave, tactile_data);
    }
  }
}

std::string EtherCATComm::ReadFirmwareVersion(uint16_t slave,
                                              uint8_t subindex) {
  uint8_t bytes[2] = {};
  int size = 2;
  if (SDORead(slave, kSdoFirmwareInfo, subindex, &size, bytes, EC_TIMEOUTRXM) <=
          0 ||
      size != 2)
    return "N/A";
  uint16_t value = static_cast<uint16_t>(bytes[0] | (bytes[1] << 8));
  return value ? ParsePackedFirmwareVersion(value) : "N/A";
}

bool EtherCATComm::QueryFirmwareUpdateResults(FirmwareUpdateResults* results) {
  if (results == nullptr) return false;
  auto read_result = [this](uint8_t cmd, FirmwareResult* out) -> bool {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kFirmwareQueryTimeoutMs);
    int size = sizeof(cmd);
    if (SDOWrite(1, kSdoFirmwareUpdate, 0x01, size, &cmd, EC_TIMEOUTRXM) <= 0) {
      GHAND_LOG_ERROR("Failed to issue firmware result query command 0x"
                      << std::hex << static_cast<int>(cmd));
      return false;
    }

    while (std::chrono::steady_clock::now() < deadline) {
      std::uint8_t state = 0xFF;
      size = sizeof(state);
      const int state_read =
          SDORead(1, kSdoFirmwareUpdate, 0x02, &size, &state, EC_TIMEOUTRXM);
      std::uint8_t result = 0;
      size = sizeof(result);
      const int result_read =
          SDORead(1, kSdoFirmwareUpdate, 0x03, &size, &result, EC_TIMEOUTRXM);
      if (state_read > 0 && result_read > 0 && state == 0) {
        const auto firmware_result = static_cast<FirmwareResult>(result);
        if (IsFinalFirmwareResult(firmware_result)) {
          *out = firmware_result;
          return true;
        }
        if (firmware_result != FirmwareResult::kPending) {
          GHAND_LOG_ERROR("Firmware result query returned invalid result "
                          << static_cast<int>(result) << " for command 0x"
                          << std::hex << static_cast<int>(cmd));
          return false;
        }
      }
      std::this_thread::sleep_for(
          std::chrono::milliseconds(kFirmwareQueryPollMs));
    }

    GHAND_LOG_ERROR(
        "Timed out waiting for firmware update result query (command 0x"
        << std::hex << static_cast<int>(cmd) << ")");
    return false;
  };

  *results = FirmwareUpdateResults{};
  const bool lite1 = UsesLite1Layout(config_);
  bool ok = true;
  ok = read_result(0xA1, &results->main) && ok;
  if (!lite1) ok = read_result(0xA2, &results->position_sensor) && ok;
  ok = read_result(0xA3, &results->tactile_board) && ok;
  ok = read_result(0xA4, &results->motor_driver) && ok;
  if (!lite1) ok = read_result(0xA5, &results->thumb_tactile) && ok;
  if (!lite1) ok = read_result(0xA6, &results->finger_tactile) && ok;
  return ok;
}

SdkError EtherCATComm::ExecuteSdoCommand(uint16_t slave, uint16_t index,
                                         uint8_t command,
                                         uint8_t command_subindex,
                                         uint8_t state_subindex,
                                         uint8_t result_subindex) {
  if (SDOWrite(slave, index, command_subindex, 1, &command, EC_TIMEOUTRXM) <= 0)
    return SdkError::TRANSPORT_ERROR;
  std::this_thread::sleep_for(std::chrono::milliseconds(kSdoWriteSettleMs));
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (std::chrono::steady_clock::now() < deadline) {
    uint8_t state = 0xFF, result = 0;
    int size = 1;
    if (SDORead(slave, index, state_subindex, &size, &state, EC_TIMEOUTRXM) <=
        0)
      return SdkError::TRANSPORT_ERROR;
    if (state == 0) {
      size = 1;
      if (SDORead(slave, index, result_subindex, &size, &result,
                  EC_TIMEOUTRXM) <= 0)
        return SdkError::TRANSPORT_ERROR;
      if (result) {
        return result == 1 ? SdkError::OK : SdkError::DEVICE_REJECTED;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return SdkError::TIMEOUT;
}

SdkError EtherCATComm::GetHandStateMachine(uint16_t slave,
                                           HandRuntimeState* state) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).empty() || !state)
    return SdkError::INVALID_ARGUMENT;
  uint8_t value = 0;
  int size = 1;
  if (SDORead(slave, kSdoRuntimeState, 0, &size, &value, EC_TIMEOUTRXM) <= 0) {
    return SdkError::TRANSPORT_ERROR;
  }
  if (size != 1) return SdkError::PROTOCOL_ERROR;
  *state = static_cast<HandRuntimeState>(value);
  return SdkError::OK;
}

SdkError EtherCATComm::WriteSdoParameters(uint16_t slave, uint16_t index,
                                          const std::vector<uint8_t>& bytes) {
  auto payload = bytes;
  if (SDOWrite(slave, index, 1, static_cast<int>(payload.size()),
               payload.data(), EC_TIMEOUTRXM) <= 0)
    return SdkError::TRANSPORT_ERROR;
  std::vector<uint8_t> readback(bytes.size());
  int size = static_cast<int>(readback.size());
  if (SDORead(slave, index, 1, &size, readback.data(), EC_TIMEOUTRXM) <= 0)
    return SdkError::TRANSPORT_ERROR;
  if (size != static_cast<int>(bytes.size()) || readback != bytes)
    return SdkError::PROTOCOL_ERROR;
  return ExecuteSdoCommand(slave, index, 0xA1, 2, 3, 4);
}

SdkError EtherCATComm::GetStallTolerances(uint16_t slave,
                                          std::map<JointId, uint8_t>* values) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).empty() || !values)
    return SdkError::INVALID_ARGUMENT;
  SdkError error = ExecuteSdoCommand(slave, kSdoStallToleranceIndex, 0xA2, 2, 3, 4);
  if (error != SdkError::OK) return error;
  uint8_t bytes[13] = {};
  int size = 13;
  if (SDORead(slave, kSdoStallToleranceIndex, 1, &size, bytes, EC_TIMEOUTRXM) <= 0)
    return SdkError::TRANSPORT_ERROR;
  if (size != 13) return SdkError::PROTOCOL_ERROR;
  values->clear();
  for (size_t i = 0; i < kStallToleranceJoints.size(); ++i)
    (*values)[kStallToleranceJoints[i]] = bytes[i];
  return SdkError::OK;
}

SdkError EtherCATComm::SetStallTolerances(
    uint16_t slave, const std::map<JointId, uint8_t>& values) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).empty() || values.size() != 13)
    return SdkError::INVALID_ARGUMENT;
  std::vector<uint8_t> bytes;
  for (JointId id : kStallToleranceJoints) {
    auto it = values.find(id);
    if (it == values.end()) return SdkError::INVALID_ARGUMENT;
    bytes.push_back(it->second);
  }
  return WriteSdoParameters(slave, kSdoStallToleranceIndex, bytes);
}

SdkError EtherCATComm::GetPidParameters(uint16_t slave,
                                        std::vector<uint16_t>* values) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).empty() || !values)
    return SdkError::INVALID_ARGUMENT;
  SdkError error = ExecuteSdoCommand(slave, kSdoPidParametersIndex, 0xA2, 2, 3, 4);
  if (error != SdkError::OK) return error;
  uint8_t bytes[78] = {};
  int size = 78;
  if (SDORead(slave, kSdoPidParametersIndex, 1, &size, bytes, EC_TIMEOUTRXM) <= 0)
    return SdkError::TRANSPORT_ERROR;
  if (size != 78) return SdkError::PROTOCOL_ERROR;
  values->clear();
  for (size_t i = 0; i < 78; i += 2)
    values->push_back(static_cast<uint16_t>(bytes[i] | (bytes[i + 1] << 8)));
  return SdkError::OK;
}

SdkError EtherCATComm::SetPidParameters(uint16_t slave,
                                        const std::vector<uint16_t>& values) {
  if (!IsConnected()) return SdkError::NOT_CONNECTED;
  if (slave == 0 || TargetSlaves(slave).empty() || values.size() != 39)
    return SdkError::INVALID_ARGUMENT;
  std::vector<uint8_t> bytes;
  for (uint16_t value : values) {
    bytes.push_back(static_cast<uint8_t>(value));
    bytes.push_back(static_cast<uint8_t>(value >> 8));
  }
  return WriteSdoParameters(slave, kSdoPidParametersIndex, bytes);
}

std::vector<ConnectedHand> EtherCATComm::GetConnectedHands() {
  std::lock_guard<std::mutex> lock(context_mutex_);
  return hands_;
}
std::vector<uint16_t> EtherCATComm::TargetSlaves(uint16_t slave) {
  std::lock_guard<std::mutex> lock(context_mutex_);
  std::vector<uint16_t> result;
  for (const auto& hand : hands_)
    if (slave == 0 || hand.slave_index == slave)
      result.push_back(hand.slave_index);
  return result;
}
}  // namespace internal
}  // namespace ghand
