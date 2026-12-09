/// @file
/// @brief A Cancel never fails another statement: a call cancelled by its
/// ticket, a ticket of a call ended cancelling nothing, and calls cancelled
/// at random on a pool's connections beside calls never cancelled, none of
/// the latter failing with -920 [CLIENT Running statements] [PROTOCOL
/// Cancel 'Z'].

#include "support/server.hpp"

#include <turborel/connection.hpp>
#include <turborel/error.hpp>
#include <turborel/pool.hpp>
#include <turborel/result.hpp>
#include <turborel/settings.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals; // NOLINT(google-build-using-namespace): chrono's literals read as the waits do.

/// A query that runs for minutes: a cross join of 100,000 rows by 100,000.
constexpr const char* slow_query = "WITH RECURSIVE T(N) AS (SELECT CAST(1 AS BIGINT) FROM (VALUES (1)) AS V(X) "
                                   "UNION ALL SELECT N + 1 FROM T WHERE N < 100000) SELECT COUNT(*) FROM T A, T B";

/// A query of a second or so.
constexpr const char* second_query = "WITH RECURSIVE T(N) AS (SELECT CAST(1 AS BIGINT) FROM (VALUES (1)) AS V(X) "
                                     "UNION ALL SELECT N + 1 FROM T WHERE N < 3000) SELECT COUNT(*) FROM T A, T B";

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

/// One cancel a timer sends when its time comes: by a call's ticket, or of
/// whatever the connection runs.
struct armed {
  /// When it fires.
  std::chrono::steady_clock::time_point at;
  /// The canceller, used by the timer alone.
  std::shared_ptr<turborel::canceller> by;
  /// The call's ticket; 0 to cancel whatever runs.
  std::uint64_t ticket;
};

/// A thread that fires the cancels armed, each when its time comes, though
/// the call it was armed for has ended.
class timer {
public:
  timer() : firing_{[this] { fire(); }} {}
  timer(const timer&) = delete;
  timer(timer&&) = delete;
  timer& operator=(const timer&) = delete;
  timer& operator=(timer&&) = delete;
  ~timer() {
    {
      const std::scoped_lock holding{lock_};
      done_ = true;
    }
    woken_.notify_one();
    firing_.join();
  }

  /// Arms a cancel.
  void arm(armed cancel) {
    {
      const std::scoped_lock holding{lock_};
      queue_.push_back(std::move(cancel));
    }
    woken_.notify_one();
  }

private:
  void fire() {
    std::unique_lock holding{lock_};
    for (;;) {
      woken_.wait(holding, [this] { return done_ || !queue_.empty(); });
      if (queue_.empty()) {
        return;
      }
      armed next = std::move(queue_.front());
      queue_.erase(queue_.begin());
      holding.unlock();
      std::this_thread::sleep_until(next.at);
      try {
        if (next.ticket == 0) {
          next.by->cancel();
        } else {
          next.by->cancel_call(next.ticket);
        }
      } catch (const turborel::error&) {
        // A cancel the server did not take cancels nothing; counted.
        ++unsent_;
      }
      next.by.reset();
      holding.lock();
    }
  }

  std::atomic<std::size_t> unsent_{0};
  std::mutex lock_;
  std::condition_variable woken_;
  std::vector<armed> queue_;
  bool done_{};
  std::thread firing_;
};

} // namespace

/// Verifies: [CLIENT Running statements] A call cancelled by its ticket
/// while it runs fails with SQLCODE -920, SQLSTATE TB920; a cancel of the
/// ticket of a call that has ended sends nothing, so the statement run
/// after it runs to its end [PROTOCOL Cancel 'Z'].
TEST_CASE("a call is cancelled by its ticket, and an ended one never") {
  LIVE_OR_SKIP();
  turborel::connection conn = test::live::trusted();
  turborel::canceller canceller = conn.make_canceller();
  {
    const turborel::cancellable_call running{conn};
    std::thread cancelling{[&canceller, ticket = running.ticket()] {
      std::this_thread::sleep_for(300ms);
      canceller.cancel_call(ticket);
    }};
    const std::string failed = failure_of([&conn] { static_cast<void>(conn.query(slow_query)); });
    cancelling.join();
    CHECK(failed == "-920 TB920");
  }
  std::uint64_t ended = 0;
  {
    const turborel::cancellable_call done{conn};
    ended = done.ticket();
    CHECK(conn.query("VALUES 1").size() == 1);
  }
  std::thread late{[&canceller, ended] {
    std::this_thread::sleep_for(200ms);
    canceller.cancel_call(ended);
  }};
  const std::string after = failure_of([&conn] { static_cast<void>(conn.query(second_query)); });
  late.join();
  CHECK(after == "none");
  CHECK(failure_of([&canceller] { canceller.cancel_call(0); }).ends_with("TB910"));
}

/// Verifies: [CLIENT Running statements] On a pool of two connections,
/// calls cancelled at random within 3 ms of their start, by their ticket or
/// of whatever the connection runs, the cancel often landing after the call
/// has ended and its connection gone back, beside calls never cancelled:
/// none of the latter fails with -920, as a connection a Cancel is in
/// flight for sends nothing until it is answered, and a ticket's cancel
/// sends nothing once its call has ended [PROTOCOL Cancel 'Z'].
TEST_CASE("a late cancel never fails a statement it was not armed for") {
  LIVE_OR_SKIP();
  turborel::pool_config config;
  config.max = 2;
  config.max_idle = 2;
  config.wait = 10s;
  turborel::pool pool =
      turborel::pool::of(turborel::settings::from_uri("turborel://ann@127.0.0.1:" + std::to_string(test::live::port) +
                                                      "/?tls_mode=disable&application_name=cancels"),
                         config);
  timer firing;
  std::atomic<bool> stop{false};
  std::atomic<std::size_t> innocent_runs{0};
  std::atomic<std::size_t> innocent_cancelled{0};
  std::atomic<std::size_t> armed_runs{0};
  const auto cancelling = [&](unsigned seed) {
    std::mt19937 random{seed};
    std::uniform_int_distribution<int> within{0, 3000};
    while (!stop.load()) {
      turborel::pooled held = pool.get();
      auto by = std::make_shared<turborel::canceller>(held->make_canceller());
      const turborel::cancellable_call call{*held};
      const bool by_ticket = (random() % 2) == 0;
      firing.arm(armed{
          .at = std::chrono::steady_clock::now() + std::chrono::microseconds{within(random)},
          .by = std::move(by),
          .ticket = by_ticket ? call.ticket() : 0,
      });
      static_cast<void>(failure_of([&held] { static_cast<void>(held->query("VALUES 1")); }));
      ++armed_runs;
    }
  };
  const auto innocent = [&] {
    while (!stop.load()) {
      turborel::pooled held = pool.get();
      if (failure_of([&held] { static_cast<void>(held->query("VALUES 1")); }) == "-920 TB920") {
        ++innocent_cancelled;
      }
      ++innocent_runs;
    }
  };
  std::vector<std::thread> callers;
  callers.emplace_back(cancelling, 1U);
  callers.emplace_back(cancelling, 2U);
  callers.emplace_back(innocent);
  callers.emplace_back(innocent);
  std::this_thread::sleep_for(5s);
  stop = true;
  for (std::thread& caller : callers) {
    caller.join();
  }
  CHECK(armed_runs.load() > 0);
  CHECK(innocent_runs.load() > 0);
  CHECK(innocent_cancelled.load() == 0);
}
