// The text of an error of the operating system, for messages.
#pragma once

#include <gopp/errors.hpp>
#include <gopp/syscall.hpp>

#include <string>
#include <system_error>

namespace jolt::util {

// The C library's text of the error's errno, as strerror(3) words it,
// without the call and path go++ puts before it; the error's own text if it
// has none, and "" for no error.
inline std::string ErrnoText(const gopp::error& err) {
    if (!err) return {};
    if (const auto* e = gopp::errors::As<gopp::syscall::Errno>(err)) return std::generic_category().message(e->Code);
    return std::string(err.Error().view());
}

}  // namespace jolt::util
