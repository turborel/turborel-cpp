/// @file
/// @brief Timeouts a signal interrupts: a wait made again with what is left
/// of its limit, as Turborel decides it, never the whole timeout again; and
/// a TLS handshake no server answers, failed as a timeout [CLIENT
/// Timeouts].

#include "support/frames.hpp"
#include "support/sockets.hpp"

#include <turborel/connect.hpp>
#include <turborel/connection.hpp>
#include <turborel/error.hpp>
#include <turborel/settings.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#ifndef _WIN32
#include <pthread.h>
#include <signal.h> // NOLINT(modernize-deprecated-headers): POSIX's sigaction and pthread_kill, which <csignal> does not declare.
#endif

using namespace std::chrono_literals;

namespace {

/// The SQLCODE and SQLSTATE of what `call` threw, or "none".
template <typename Call>
std::string failure_of(const Call& call) {
  try {
    call();
  } catch (const turborel::error& e) {
    return std::to_string(e.sqlcode()) + " " + std::string{e.sqlstate()};
  }
  return "none";
}

} // namespace

#ifndef _WIN32

namespace {

/// A signal handler that does nothing, so a wait it interrupts returns EINTR.
extern "C" void interrupted(int /*signal*/) {}

} // namespace

/// Verifies: [CLIENT Timeouts] A wait a signal interrupts is made again with
/// the time left of its limit, never the whole timeout again, and the
/// interruption is no failure of the connection: a read timeout of 600 ms,
/// interrupted every 50 ms, runs out after about 600 ms, not sooner and not
/// each interruption's 600 ms again.
TEST_CASE("a wait a signal interrupts keeps what is left of its timeout") {
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  // NOLINTNEXTLINE(misc-include-cleaner): POSIX declares it in a header that differs by platform.
  struct sigaction quiet{};
  // NOLINTNEXTLINE(misc-include-cleaner): POSIX declares it in a header that differs by platform.
  quiet.sa_handler = interrupted;
  sigemptyset(&quiet.sa_mask);
  struct sigaction before{};
  // NOLINTNEXTLINE(misc-include-cleaner): POSIX declares it in a header that differs by platform.
  REQUIRE(sigaction(SIGUSR1, &quiet, &before) == 0);
  turborel::mechanism trust = turborel::mechanism::trust();
  const test::sockets::silent_server ready_then_quiet{test::ready({})};
  turborel::connection conn =
      turborel::connection::connect(turborel::target::tcp("127.0.0.1", ready_then_quiet.port()), "ann", trust);
  conn.set_read_timeout(600ms);
  // NOLINTNEXTLINE(misc-include-cleaner): POSIX declares it in a header that differs by platform.
  const pthread_t waiting = pthread_self();
  std::atomic<bool> done{false};
  std::thread interrupting{[&] {
    while (!done.load()) {
      std::this_thread::sleep_for(50ms);
      pthread_kill(waiting, SIGUSR1);
    }
  }};
  const auto began = std::chrono::steady_clock::now();
  const std::string failed = failure_of([&conn] { static_cast<void>(conn.query("VALUES 1")); });
  const auto waited = std::chrono::steady_clock::now() - began;
  done = true;
  interrupting.join();
  sigaction(SIGUSR1, &before, nullptr);
  CHECK(failed == "-919 08006");
  CHECK(waited >= 550ms);
  CHECK(waited < 3s);
}

/// Verifies: [CLIENT Timeouts] A server that takes the connection and
/// never answers the TLS handshake fails it within the connect timeout,
/// SQLCODE -919, SQLSTATE 08006, told as a handshake timed out, not as a
/// server that offers no TLS, which would have the program turn TLS off.
TEST_CASE("a TLS handshake no server answers times out as such") {
  TLS_OR_SKIP();
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  const test::sockets::silent_server quiet{test::bytes{}};
  const std::string uri =
      "turborel://ann@127.0.0.1:" + std::to_string(quiet.port()) + "/?tls_mode=require&connect_timeout=1";
  std::string message;
  const auto began = std::chrono::steady_clock::now();
  const std::string failed = failure_of([&uri, &message] {
    try {
      static_cast<void>(turborel::settings::from_uri(uri).connect());
    } catch (const turborel::error& e) {
      message = e.message();
      throw;
    }
  });
  const auto waited = std::chrono::steady_clock::now() - began;
  CHECK(failed == "-919 08006");
  CHECK(message.find("timed out") != std::string::npos);
  CHECK(message.find("offers no TLS") == std::string::npos);
  CHECK(waited < 5s);
}

#endif
