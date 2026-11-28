// SPDX-FileCopyrightText: 2025-2026 GLITech
// SPDX-License-Identifier: GPL-3.0-only

#ifndef SRC_INTERNAL_LOGGING_MACROS_H_
#define SRC_INTERNAL_LOGGING_MACROS_H_

#include <sstream>

#include "ghand/logging.h"

namespace ghand {
namespace internal {

bool IsLogEnabled(LogLevel level);

}  // namespace internal
}  // namespace ghand

#define GHAND_LOG(level, ...)                                    \
  do {                                                           \
    if (ghand::internal::IsLogEnabled(level)) {                  \
      std::ostringstream _log_stream;                            \
      _log_stream << __VA_ARGS__;                                \
      ghand::Log(level, __FILE__, __LINE__, _log_stream.str());  \
    }                                                            \
  } while (0)

#define GHAND_LOG_DEBUG(x) GHAND_LOG(ghand::LogLevel::DEBUG, x)
#define GHAND_LOG_INFO(x) GHAND_LOG(ghand::LogLevel::INFO, x)
#define GHAND_LOG_WARNING(x) GHAND_LOG(ghand::LogLevel::WARNING, x)
#define GHAND_LOG_ERROR(x) GHAND_LOG(ghand::LogLevel::ERR, x)

#endif  // SRC_INTERNAL_LOGGING_MACROS_H_
