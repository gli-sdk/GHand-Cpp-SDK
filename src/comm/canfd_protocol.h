// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#ifndef SRC_COMM_CANFD_PROTOCOL_H_
#define SRC_COMM_CANFD_PROTOCOL_H_

#include <cstdint>
#include <map>
#include <vector>

namespace ghand {
namespace internal {
namespace canfd {

// CANFD single frame data
struct Frame {
  // 29-bit extended frame arbitration field (CAN ID), packed with frame
  // type/device ID/sequence by ArbitrationId.
  uint32_t id = 0;
  uint8_t data[64] = {0};  // Data field, CANFD max 64 bytes
  // Actual data length, must be one of the CANFD valid lengths:
  // 0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64.
  uint8_t len = 0;
  bool is_fd = true;  // true=CANFD format, false=standard CAN format
  // true=extended frame (29-bit ID), false=standard frame (11-bit ID)
  bool is_extended = true;
};

// Current Modbus-over-CANFD arbitration layout (Python SDK compatible).
uint32_t PackArbitration(int src_id, int dst_id, int ack, int func_code,
                         int start = 1, int end = 1, int toggle = 0,
                         int seg_num = 0);
void UnpackArbitration(uint32_t can_id, int* src_id, int* dst_id, int* ack,
                       int* func_code, int* start, int* end, int* toggle,
                       int* seg_num);

// Frames are padded to a legal DLC length, with zero-filled trailing bytes.
Frame EncodeFrame(uint32_t can_id, const uint8_t* data, uint8_t len);
Frame EncodeReadRequest(uint8_t source, uint8_t slave, uint16_t address,
                        uint16_t count, uint8_t function);
std::vector<Frame> EncodeWriteRequest(uint8_t source, uint8_t slave,
                                      uint16_t address,
                                      const std::vector<uint8_t>& data);

// One read transaction owns one assembler; I/O and deadlines stay in Comm.
class ReadResponseAssembler {
 public:
  bool Feed(int start, int end, int toggle, int segment,
            const uint8_t* data, uint8_t len, int register_count,
            std::vector<uint8_t>* out);

 private:
  std::map<int, std::vector<uint8_t>> segments_;
};

}  // namespace canfd
}  // namespace internal
}  // namespace ghand

#endif  // SRC_COMM_CANFD_PROTOCOL_H_
