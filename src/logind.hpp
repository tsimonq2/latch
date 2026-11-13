#pragma once

#include "compiler.hpp"
#include "daemon.hpp"

#include <memory>

namespace latch {

// Real logind on the system bus. inhibit() is false when the bus is down,
// which is what happens in a unit test.
class SystemLogin1 : public Login1 {
public:
    SystemLogin1();
    ~SystemLogin1() override;

    bool inhibit() override;
    void release() override;
    void set_locked(bool locked) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace latch
