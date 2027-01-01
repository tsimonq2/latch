// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "scale.hpp"

#include <cstdint>
#include <limits>

namespace latch {
namespace {

std::expected<int, std::string> fit_dimension(std::uint64_t pixels)
{
    if (pixels == 0 || pixels > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
        return std::unexpected("scaled buffer size overflows");
    }
    return static_cast<int>(pixels);
}

std::expected<ScalePlan, std::string> check_bytes(ScalePlan plan)
{
    if (plan.buffer_width > std::numeric_limits<int>::max() / 4) {
        return std::unexpected("scaled buffer size overflows");
    }
    const auto bytes = static_cast<std::uint64_t>(plan.buffer_width) * 4u *
                       static_cast<std::uint64_t>(plan.buffer_height);
    if (bytes > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
        return std::unexpected("scaled buffer size overflows");
    }
    return plan;
}

} // namespace

std::expected<ScalePlan, std::string> plan_scale(int surface_width,
                                                 int surface_height,
                                                 std::optional<std::uint32_t> fractional_120ths,
                                                 int integer_scale)
{
    if (surface_width <= 0 || surface_height <= 0) {
        return std::unexpected("surface size must be positive");
    }
    ScalePlan plan;
    plan.destination_width = surface_width;
    plan.destination_height = surface_height;
    if (fractional_120ths) {
        if (*fractional_120ths == 0) {
            return std::unexpected("fractional scale must not be 0");
        }
        // fractional-scale-v1: halfway away from zero. The +60 rounds .5 up
        // for a positive size, then integer division finishes the step.
        const auto num = static_cast<std::uint64_t>(*fractional_120ths);
        auto axis = [&](int surface) -> std::expected<int, std::string> {
            auto pixels = (static_cast<std::uint64_t>(surface) * num + 60u) / 120u;
            if (pixels == 0) {
                pixels = 1;
            }
            return fit_dimension(pixels);
        };
        auto width = axis(surface_width);
        if (!width) {
            return std::unexpected(width.error());
        }
        auto height = axis(surface_height);
        if (!height) {
            return std::unexpected(height.error());
        }
        plan.fractional = true;
        plan.buffer_scale = 1;
        plan.buffer_width = *width;
        plan.buffer_height = *height;
        return check_bytes(plan);
    }
    if (integer_scale <= 0) {
        return std::unexpected("integer scale must be at least 1");
    }
    auto width = fit_dimension(static_cast<std::uint64_t>(surface_width) * static_cast<std::uint64_t>(integer_scale));
    if (!width) {
        return std::unexpected(width.error());
    }
    auto height = fit_dimension(static_cast<std::uint64_t>(surface_height) * static_cast<std::uint64_t>(integer_scale));
    if (!height) {
        return std::unexpected(height.error());
    }
    plan.buffer_scale = integer_scale;
    plan.buffer_width = *width;
    plan.buffer_height = *height;
    return check_bytes(plan);
}

} // namespace latch
