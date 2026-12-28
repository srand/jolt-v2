// A test server's handlers, which its test must outlive.
#pragma once

#include <gopp/sync.hpp>

#include <memory>
#include <mutex>

namespace jolt::testing {

// httptest::Server's Close doesn't wait for the handlers of HTTP/2 requests
// whose client is gone: one that sleeps goes on after the test, and uses
// what the test's fixture held. A handler that captures the fixture enters
// the gate first, holding a copy of the gate itself, and the fixture's
// TearDown closes the gate, which waits for the handlers inside:
//
//   [this, gate = gate](auto& w, auto& r) {
//       auto inside = gate.Enter();
//       if (!inside) return;
class HandlerGate {
    struct state {
        gopp::sync::Mutex mu;
        bool closed = false;
        gopp::sync::WaitGroup inside;
    };
    std::shared_ptr<state> s_ = std::make_shared<state>();

public:
    // Whether the handler may run; it is inside until this is destroyed.
    std::shared_ptr<void> Enter() const {
        std::lock_guard lock(s_->mu);
        if (s_->closed) return nullptr;
        s_->inside.Add(1);
        return {s_.get(), [s = s_](void*) { s->inside.Done(); }};
    }
    void Close() const {
        {
            std::lock_guard lock(s_->mu);
            s_->closed = true;
        }
        s_->inside.Wait();
    }
};

}  // namespace jolt::testing
