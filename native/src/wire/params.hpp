// Domain: service-link
// Reading the params of a request, and the records of the server as values of the transport. What does not fit throws
// Refused with InvalidArgument.
#pragma once

#include "lapilli/json.hpp"

#include <portus/json.hpp>

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

namespace revisor::wire {

[[noreturn]] void refuse_params(const std::string& message);
/** Any other member is refused. */
void known_members(const portus::Json& params, std::initializer_list<std::string_view> names);
/** Not empty and at most `max` bytes. */
std::optional<std::string> optional_text(const portus::Json& params, const char* name, std::size_t max);
std::string required_text(const portus::Json& params, const char* name, std::size_t max);
std::optional<std::int64_t> optional_integer(const portus::Json& params, const char* name, std::int64_t min, std::int64_t max);
/** False when absent. */
bool flag(const portus::Json& params, const char* name);

/** A number with a fraction becomes its decimal text: the transport has none. Undefined members stay out. */
portus::Json to_wire(const lapilli::Json& value);
/** A value of the transport as the server's code reads it. */
lapilli::Json from_wire(const portus::Json& value);
/** The text of a record's member, or "". */
std::string text_of(const lapilli::Json& record, const char* name);

} // namespace revisor::wire
