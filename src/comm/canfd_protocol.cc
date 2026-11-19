// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#include "canfd_protocol.h"

#include <algorithm>
#include <cstring>

namespace ghand {
namespace internal {
namespace canfd {

static const uint8_t kCanfdLengths[] = {0, 1, 2, 3, 4, 5, 6, 7,
                                        8, 12, 16, 20, 24, 32, 48, 64};

static uint8_t NearestCanfdLength(uint8_t len) {
  for (uint8_t vl : kCanfdLengths) {
    if (vl >= len) return vl;
  }
  return 64;
}

uint32_t PackArbitration(int src_id, int dst_id, int ack,
                                    int func_code, int start, int end,
                                    int toggle, int seg_num) {
  return ((src_id & 0x3F) << 23) | ((dst_id & 0x3F) << 17) |
         ((ack & 0x01) << 16) | ((func_code & 0xFF) << 8) |
         ((start & 0x01) << 7) | ((end & 0x01) << 6) | ((toggle & 0x01) << 5) |
         (seg_num & 0x1F);
}

void UnpackArbitration(uint32_t can_id, int* src_id, int* dst_id,
                                  int* ack, int* func_code, int* start,
                                  int* end, int* toggle, int* seg_num) {
  if (src_id) *src_id = (can_id >> 23) & 0x3F;
  if (dst_id) *dst_id = (can_id >> 17) & 0x3F;
  if (ack) *ack = (can_id >> 16) & 0x01;
  if (func_code) *func_code = (can_id >> 8) & 0xFF;
  if (start) *start = (can_id >> 7) & 0x01;
  if (end) *end = (can_id >> 6) & 0x01;
  if (toggle) *toggle = (can_id >> 5) & 0x01;
  if (seg_num) *seg_num = can_id & 0x1F;
}

Frame EncodeFrame(uint32_t can_id, const uint8_t* data, uint8_t len) {
  Frame frame;
  frame.id = can_id;
  if (len > sizeof(frame.data)) return frame;
  if (len != 0) std::memcpy(frame.data, data, len);
  frame.len = NearestCanfdLength(len);
  return frame;
}

Frame EncodeReadRequest(uint8_t source, uint8_t slave, uint16_t address,
                        uint16_t count, uint8_t function) {
  const uint8_t data[] = {static_cast<uint8_t>(address >> 8),
                          static_cast<uint8_t>(address),
                          static_cast<uint8_t>(count >> 8),
                          static_cast<uint8_t>(count)};
  return EncodeFrame(PackArbitration(source, slave, 0, function), data, 4);
}

std::vector<Frame> EncodeWriteRequest(uint8_t source, uint8_t slave,
                                      uint16_t address,
                                      const std::vector<uint8_t>& data) {
  if (data.empty() || data.size() % 2 != 0 || data.size() > 246) return {};
  const uint8_t function = data.size() == 2 ? 0x06 : 0x10;
  std::vector<uint8_t> payload = {static_cast<uint8_t>(address >> 8),
                                 static_cast<uint8_t>(address)};
  if (function == 0x10) {
    const size_t count = data.size() / 2;
    payload.push_back(static_cast<uint8_t>(count >> 8));
    payload.push_back(static_cast<uint8_t>(count));
    payload.push_back(static_cast<uint8_t>(data.size()));
  }
  payload.insert(payload.end(), data.begin(), data.end());
  std::vector<Frame> frames;
  const size_t total = (payload.size() + 63) / 64;
  for (size_t segment = 0; segment < total; ++segment) {
    const size_t offset = segment * 64;
    const uint8_t len = static_cast<uint8_t>(
        std::min(size_t{64}, payload.size() - offset));
    frames.push_back(EncodeFrame(
        PackArbitration(source, slave, 0, function, segment == 0,
                        segment + 1 == total, segment % 2,
                        static_cast<int>(segment)),
        payload.data() + offset, len));
  }
  return frames;
}

bool ReadResponseAssembler::Feed(int start, int end, int toggle, int segment,
                                 const uint8_t* data, uint8_t len,
                                 int register_count,
                                 std::vector<uint8_t>* out) {
  if (!data || !out || len > 64 || register_count <= 0) return false;
  // Preserve existing receive rules, including DLC padding and prefix removal.
  if (start == 1 && end == 1) {
    if (len < register_count * 2 + 1) return false;
    out->assign(data + 1, data + 1 + register_count * 2);
    return true;
  }
  if ((start == 1 && segment != 0) || (segment == 0 && start != 1) ||
      toggle != segment % 2 ||
      (segment > 0 && !segments_.count(segment - 1))) return false;
  std::vector<uint8_t> bytes(data, data + len);
  if (segment == 0 && !bytes.empty()) bytes.erase(bytes.begin());
  segments_[segment] = std::move(bytes);
  if (end != 1) return false;
  out->clear();
  for (const auto& part : segments_)
    out->insert(out->end(), part.second.begin(), part.second.end());
  if (segments_.size() != static_cast<size_t>(segment + 1)) return false;
  if (out->size() < static_cast<size_t>(register_count * 2)) {
    segments_.clear();
    return false;
  }
  out->resize(register_count * 2);
  return true;
}

}  // namespace canfd
}  // namespace internal
}  // namespace ghand
