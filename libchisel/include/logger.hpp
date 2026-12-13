//
// Created by Giuseppe Francione on 20/10/25.
//

/**
 * @file logger.hpp
 * @brief Static thread-safe Logger facade dispatching messages to registered ILogSink instances.
 *
 * This file defines the Logger class, which serves as the global entry
 * point for all logging within the library. It delegates log messages
 * to one or more registered ILogSink implementations.
 */

#ifndef CHISEL_LOGGER_HPP
#define CHISEL_LOGGER_HPP

#include "log_sink.hpp"
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace chisel {


/**
 * @brief Process-wide, mutex-synchronized logging facade forwarding messages to registered sinks.
 *
 * Provides a global, thread-safe entry point for logging. It delegates
 * log messages to all registered ILogSink implementations.
 */
class Logger {
public:
    /**
     * @brief Appends an owned non-null ILogSink to the global sink list (thread-safe).
     * @param sink Unique pointer to a sink implementation.
     */
    static void add_sink(std::unique_ptr<ILogSink> sink);

    /**
     * @brief Removes and destroys all registered log sinks (thread-safe).
     */
    static void clear_sinks();

    /**
     * @brief Unregisters and destroys the sink matching a raw pointer, if present (thread-safe).
     *
     * Used by callers that register a scoped sink (e.g. Chisel::recompress()'s
     * observer bridge) and need to unregister exactly that instance afterwards,
     * without disturbing other sinks registered elsewhere in the process.
     * This operation is thread-safe. No-op if the sink isn't currently registered.
     * @param sink Raw pointer to the sink to remove (as returned by the caller
     * before add_sink() took ownership of it).
     */
    static void remove_sink(const ILogSink* sink);

    /**
     * @brief Dispatches a log message and tag to every registered sink under lock (thread-safe).
     * @param level Severity level.
     * @param msg Message text.
     * @param tag Optional tag (default: "chisel").
     */
    static void log(LogLevel level,
                    std::string_view msg,
                    std::string_view tag = "chisel");

    /**
     * @brief Maps LogLevel to its uppercase label ("ALL", "DEBUG", "INFO", "WARN", "ERROR", "OFF").
     * @param level The enum value.
     * @return Constant C-string label (e.g., "DEBUG", "INFO", "WARN"), or "" for unknown values.
     */
    static const char* level_to_string(const LogLevel level) {
        switch (level) {
            case LogLevel::All:     return "ALL";
            case LogLevel::Debug:   return "DEBUG";
            case LogLevel::Info:    return "INFO";
            case LogLevel::Warning: return "WARN";
            case LogLevel::Error:   return "ERROR";
            case LogLevel::Off:     return "OFF";
        }
        return "";
    }

    /**
     * @brief Parses an uppercase level name ("ALL", "DEBUG", "INFO", "WARNING", "OFF"), defaulting to Error.
     * @param level The string value (e.g., "DEBUG", "INFO").
     * @return The corresponding LogLevel enum.
     */
    static LogLevel string_to_level(const std::string& level) {
        if (level == "ALL")
            return LogLevel::All;
        if (level == "DEBUG")
            return LogLevel::Debug;
        if (level == "INFO")
            return LogLevel::Info;
        if (level == "WARNING")
            return LogLevel::Warning;
        if (level == "OFF")
            return LogLevel::Off;
        return LogLevel::Error; // Default fallback
    }
private:
    /// List of all registered sink implementations.
    static std::vector<std::unique_ptr<ILogSink>> sinks_;
    /// Protects access to the sinks_ vector.
    static std::mutex mtx_;
};

} // namespace chisel

#endif //CHISEL_LOGGER_HPP