//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file processor_registry.hpp
 * @brief Registry that owns built-in IProcessor instances and resolves them by MIME or extension.
 */

#ifndef CHISEL_PROCESSOR_REGISTRY_HPP
#define CHISEL_PROCESSOR_REGISTRY_HPP

#include "processor.hpp"
#include <memory>
#include <set>
#include <string_view>
#include <vector>
#include <string>

namespace chisel {

/**
 * @brief Owns all registered IProcessor instances and resolves processors by MIME type or extension.
 *
 * @details The ProcessorRegistry owns and manages the lifetime of all concrete
 * IProcessor implementations. It provides lookup facilities to find
 * processors that can handle a given MIME type or file extension.
 *
 * The registry is typically instantiated once per execution and passed
 * to a ProcessorExecutor.
 */
class ProcessorRegistry {
public:
    /**
     * @brief Instantiates and registers all 57 built-in processors in fixed pipeline order.
     *
     * The constructor instantiates all built-in IProcessor implementations
     * (e.g. PngProcessor, JpegProcessor, FlacoutProcessor) and stores
     * them internally.
     */
    ProcessorRegistry();

    /**
     * @brief Returns all registered processors matching a MIME type exactly, in registration order.
     * @param mime MIME type string (e.g. "image/png").
     * @return A vector of non-owning pointers to processors that can
     * handle this MIME type.
     */
    [[nodiscard]] std::vector<IProcessor*> find_by_mime(const std::string& mime) const;

    /**
     * @brief Reports whether at least one registered processor accepts the exact MIME type string.
     * @param mime MIME type to check
     * @return true if this MIME type is supported by at least one Processor, false otherwise
     */
    [[nodiscard]] bool supports_mime(const std::string& mime) const;

    /**
     * @brief Returns all registered processors matching a leading-dot extension case-insensitively.
     *
     * Comparison is case-insensitive.
     *
     * @param ext File extension (including the dot, e.g. ".png").
     * @return A vector of non-owning pointers to processors that can
     * handle this extension.
     */
    [[nodiscard]] std::vector<IProcessor*> find_by_extension(const std::string& ext) const;

    /**
     * @brief The kind of file an extension is, as the first processor that supports it declares.
     * @param extension With or without its dot, in any case (e.g. "png", ".PNG").
     * @return FileCategory::Unknown when no processor supports it.
     */
    [[nodiscard]] FileCategory category(std::string_view extension) const;

    /// @brief The names ProcessingOptions::format_iterations takes, sorted.
    [[nodiscard]] std::set<std::string_view> zopfli_formats() const;

    /**
     * @brief Returns a read-only view of all registered processor instances in registration order.
     * @return Constant reference to the internal vector of unique_ptr<IProcessor>.
     */
    [[nodiscard]] const std::vector<std::unique_ptr<IProcessor>>& all() const { return processors_; }

private:
    /// Owned instances of all registered processors.
    std::vector<std::unique_ptr<IProcessor>> processors_;
};

} // namespace chisel

#endif // CHISEL_PROCESSOR_REGISTRY_HPP