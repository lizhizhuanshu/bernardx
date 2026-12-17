#pragma once

#include <asio.hpp>

#include <chrono>

// What bernard-engine's HttpContext::Stop() does once a run is over. The
// embedder runs the library hooks first — HttpLibrary::Close() and
// AsyncIOLibrary::Close() abort whatever is in flight — then stops the io
// thread and runs the completions that became READY instead of discarding
// them: the aborted reads and timers resume their coroutines, which unwind and
// let go of their client, connection and runtime. io_context::stop() alone
// drops the completions and parks those frames for good; LSan on
// bernardx_test found them at exit (a websocket read loop left cinatra's
// detached timeout guard behind per fixture).
//
// Call once the io_context's own thread is stopped and joined; the ready
// handlers then run here, on the caller's thread. Pending I/O and long timers
// do not hold it up — poll() only runs what is already ready and returns 0
// when nothing is — so a straggler nobody aborted costs nothing. The budget
// only guards against a handler that keeps re-posting itself.
inline void DrainReadyHandlers(asio::io_context& ioc) {
    ioc.restart();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (ioc.poll() > 0 && std::chrono::steady_clock::now() < deadline) {
    }
}
