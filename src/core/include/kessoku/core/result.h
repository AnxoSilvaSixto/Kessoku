#pragma once

#include "kessoku/core/error.h"
#include <cassert>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace kessoku::core {

template <typename T>
class [[nodiscard]] Result {
public:
    [[nodiscard]] static Result Ok(T&& value) {
        return Result(std::in_place_index<0>, std::move(value));
    }

    [[nodiscard]] static Result Err(ErrorCode code, std::string_view message) {
        return Result(std::in_place_index<1>,
                      Error{code, std::string{message}});
    }

    [[nodiscard]] bool IsOk() const noexcept { return storage_.index() == 0; }
    [[nodiscard]] bool IsErr() const noexcept { return storage_.index() == 1; }

    [[nodiscard]] const T& Value() const {
        assert(IsOk());
        return std::get<0>(storage_);
    }

    [[nodiscard]] T& Value() {
        assert(IsOk());
        return std::get<0>(storage_);
    }

    [[nodiscard]] const Error& GetError() const {
        assert(IsErr());
        return std::get<1>(storage_);
    }

    // Non-copyable
    Result(const Result&) = delete;
    Result& operator=(const Result&) = delete;

    // Moves inherit their exception specification from the payload. Move
    // assignment is available only when both alternatives are move-assignable
    // (Player deliberately deletes move assignment); no caller assigns a
    // Result after construction.
    Result(Result&&) = default;
    Result& operator=(Result&&) = default;

private:
    template <typename... Args>
    Result(std::in_place_index_t<0> tag, Args&&... args)
        : storage_(tag, std::forward<Args>(args)...) {}

    template <typename... Args>
    Result(std::in_place_index_t<1> tag, Args&&... args)
        : storage_(tag, std::forward<Args>(args)...) {}

    std::variant<T, Error> storage_;
};

using Status = Result<void>;

template <>
class [[nodiscard]] Result<void> {
public:
    [[nodiscard]] static Result<void> Ok() {
        return Result<void>(std::in_place_index<0>);
    }

    [[nodiscard]] static Result<void> Err(ErrorCode code, std::string_view message) {
        return Result<void>(std::in_place_index<1>,
                            Error{code, std::string{message}});
    }

    [[nodiscard]] bool IsOk() const noexcept { return storage_.index() == 0; }
    [[nodiscard]] bool IsErr() const noexcept { return storage_.index() == 1; }

    [[nodiscard]] const Error& GetError() const {
        assert(IsErr());
        return std::get<1>(storage_);
    }

    Result(const Result&) = delete;
    Result& operator=(const Result&) = delete;

    Result(Result&&) = default;
    Result& operator=(Result&&) = default;

private:
    template <typename... Args>
    explicit Result(std::in_place_index_t<0> tag, Args&&... args)
        : storage_(tag, std::forward<Args>(args)...) {}

    template <typename... Args>
    Result(std::in_place_index_t<1> tag, Args&&... args)
        : storage_(tag, std::forward<Args>(args)...) {}

    std::variant<std::monostate, Error> storage_;
};

} // namespace kessoku::core
