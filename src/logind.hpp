// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#pragma once

#include "compiler.hpp"
#include "daemon.hpp"

#include <QString>

#include <memory>
#include <string_view>

namespace latch {

// Real logind on the system bus. inhibit() is false when the bus is down,
// which is what happens in a unit test.
class SystemLogin1 : public Login1 {
public:
    SystemLogin1();
    ~SystemLogin1() override;

    bool inhibit(std::string_view what) override;
    void release() override;
    void set_locked(bool locked) override;
    void emit_unlock() override;

    // Empty when logind has no session for this process.
    QString session_path() const;
    // True when logind reports LockedHint on the current session.
    bool locked_hint() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace latch
