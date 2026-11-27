// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#ifndef SRC_COMM_CALLBACK_GUARD_H_
#define SRC_COMM_CALLBACK_GUARD_H_

#include <exception>
#include <utility>

#include "logging_macros.h"

namespace ghand {

template <typename Callback, typename... Args>
void InvokeCallback(const char* backend, const char* name, Callback& callback,
                    Args&&... args) {
  try {
    callback(std::forward<Args>(args)...);
  } catch (const std::exception& e) {
    GHAND_LOG_ERROR(backend << " " << name << " callback failed: " << e.what());
  } catch (...) {
    GHAND_LOG_ERROR(backend << " " << name
                            << " callback failed with unknown exception");
  }
}

}  // namespace ghand

#endif  // SRC_COMM_CALLBACK_GUARD_H_
