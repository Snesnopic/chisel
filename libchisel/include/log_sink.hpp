//
// Created by Giuseppe Francione on 20/10/25.
//

/**
 * @file log_sink.hpp
 * @brief Defines LogLevel and the ILogSink interface for log output backends.
 *
 * This file contains the ILogSink interface and the LogLevel enumeration,
 * which decouple the Logger from the actual log output mechanism
 * (e.g., console, file).
 */

#ifndef CHISEL_LOG_SINK_HPP
#define CHISEL_LOG_SINK_HPP

#include <string_view>

namespace chisel {

/**
 * @brief Ordered severity levels for filtering and tagging library log messages.
 *
 * These levels indicate the importance and type of a log entry.
 * They can be used by sinks to filter or format output accordingly.
 */
enum class LogLevel {
    All = 0, ///< Lowest level, logs everything
    Debug,   ///< Detailed diagnostic information, useful for developers
    Info,    ///< General informational messages about normal operation
    Warning, ///< Indications of potential issues or unexpected states
    Error,   ///< Errors that require attention or intervention
    Off      ///< Highest level, disables logging entirely
};

/**
 * @brief Abstract destination interface that receives log messages from Logger.
 *
 * Implementations of ILogSink define how log messages are delivered
 * (e.g. console, file, syslog). The Logger class delegates to the
 * currently installed sinks.
 */
struct ILogSink {
    virtual ~ILogSink() = default;

    /**
     * @brief Receives a log entry from Logger while Logger's internal mutex is held.
     *
     * This is the core function called by the Logger facade.
     * Implementations must handle thread-safety if required.
     *
     * @param level Severity level of the message.
     * @param message The message text.
     * @param tag Optional tag identifying the source component (e.g., "jpeg_processor").
     */
    virtual void log(LogLevel level,
                     std::string_view message,
                     std::string_view tag) = 0;
};

} // namespace chisel

#endif // CHISEL_LOG_SINK_HPP