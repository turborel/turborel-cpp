/// @file
/// @brief A prepared statement's server resource released as the program
/// lets go of it, by turborel-c as its handle is freed: the last statement
/// of its number dropped or moved over, deallocated once before the next
/// request, never of a session renewed, so a connection that prepares as
/// each request comes never holds SERVER.MAX_STATEMENTS of them [CLIENT
/// Prepared statements] [PROTOCOL Deallocate 'D'].

#include "support/frames.hpp"
#include "support/server.hpp"

#include <turborel/connect.hpp>
#include <turborel/connection.hpp>
#include <turborel/params.hpp>
#include <turborel/result.hpp>
#include <turborel/statement.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace {

/// The kinds of the frames the client wrote, in order, as letters.
std::string kinds_of(const test::bytes& written) {
  std::string kinds;
  std::size_t at = 0;
  while (at + 5 <= written.size()) {
    kinds.push_back(static_cast<char>(written.at(at)));
    std::uint32_t length = 0;
    for (std::size_t i = 0; i < 4; ++i) {
      length |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(written.at(at + 1 + i))) << (8U * i);
    }
    at += 5 + std::size_t{length};
  }
  return kinds;
}

/// A connection the script answers with `replies` after Ready granting
/// `granted`, asking for those alone.
test::scripted_connection scripted(std::initializer_list<std::string_view> granted,
                                   std::initializer_list<test::bytes> replies) {
  turborel::connect_options options;
  options.ask_none();
  for (const std::string_view name : granted) {
    options.ask(name);
  }
  test::bytes server = test::ready(granted);
  for (const test::bytes& reply : replies) {
    server.insert(server.end(), reply.begin(), reply.end());
  }
  return test::open_scripted(std::move(server), options);
}

} // namespace

/// Verifies: [CLIENT Prepared statements] A statement the program lets go
/// of is deallocated before the connection's next request, a prepare or a
/// query, nothing sent as it is dropped; one deallocated by the program is
/// not deallocated again [PROTOCOL Deallocate 'D'].
TEST_CASE("a statement let go of is deallocated before the next request") {
  {
    auto [conn, stream] =
        scripted({}, {test::frame("prepared-empty"), test::complete(), test::frame("prepared-empty")});
    {
      const turborel::statement first = conn.prepare("VALUES 1");
      CHECK(first.parameter_count() == 0);
    }
    CHECK(kinds_of(stream->written()) == "HP");
    static_cast<void>(conn.prepare("VALUES 2"));
    CHECK(kinds_of(stream->written()) == "HPDP");
  }
  {
    auto [conn, stream] = scripted({}, {test::frame("prepared-empty"), test::complete(), test::complete()});
    {
      const turborel::statement first = conn.prepare("VALUES 1");
    }
    static_cast<void>(conn.query("COMMIT"));
    CHECK(kinds_of(stream->written()) == "HPDQ");
  }
  auto [conn, stream] = scripted({}, {test::frame("prepared-empty"), test::complete(), test::frame("prepared-empty")});
  {
    const turborel::statement first = conn.prepare("VALUES 1");
    conn.deallocate(first);
  }
  static_cast<void>(conn.prepare("VALUES 2"));
  CHECK(kinds_of(stream->written()) == "HPDP");
}

/// Verifies: [CLIENT Prepared statements] A statement moved over is let go
/// of as one dropped; one moved from names none, and letting go of it
/// deallocates nothing; a statement describe made shares its number, the
/// last of the two let go of deallocating it [PROTOCOL Describe 'Y'].
TEST_CASE("moves and descriptions deallocate a number once") {
  {
    auto [conn, stream] = scripted({}, {
                                           test::frame("prepared-empty"),
                                           test::frame("prepared-empty"),
                                           test::complete(),
                                           test::frame("prepared-empty"),
                                       });
    turborel::statement held = conn.prepare("VALUES 1");
    held = conn.prepare("VALUES 2");
    const turborel::statement taken = std::move(held);
    static_cast<void>(conn.prepare("VALUES 3"));
    CHECK(kinds_of(stream->written()) == "HPPDP");
  }
  auto [conn, stream] = scripted({"describe"}, {
                                                   test::frame("prepared-empty"),
                                                   test::frame("prepared-empty"),
                                                   test::frame("prepared-empty"),
                                                   test::complete(),
                                                   test::frame("prepared-empty"),
                                               });
  std::unique_ptr<turborel::statement> described;
  {
    const turborel::statement first = conn.prepare("VALUES 1");
    described = std::make_unique<turborel::statement>(conn.describe(first));
  }
  const turborel::statement second = conn.prepare("VALUES 2");
  CHECK(kinds_of(stream->written()) == "HPYP");
  described.reset();
  static_cast<void>(conn.prepare("VALUES 3"));
  CHECK(kinds_of(stream->written()) == "HPYPDP");
}

/// Verifies: [CLIENT Prepared statements] A Reset takes every statement of
/// the session, so one prepared before it and let go of after is not
/// deallocated; nor is one let go of after its connection is [PROTOCOL
/// Reset 'W'].
TEST_CASE("a statement of a session renewed or gone is deallocated by none") {
  auto [conn, stream] =
      scripted({"reset"}, {test::frame("prepared-empty"), test::complete(), test::frame("prepared-empty")});
  {
    const turborel::statement first = conn.prepare("VALUES 1");
    conn.reset();
  }
  static_cast<void>(conn.prepare("VALUES 2"));
  CHECK(kinds_of(stream->written()) == "HPWP");
  std::unique_ptr<turborel::statement> outliving;
  {
    auto [gone, script] = scripted({}, {test::frame("prepared-empty")});
    outliving = std::make_unique<turborel::statement>(gone.prepare("VALUES 1"));
  }
  outliving.reset();
}

/// Verifies: [CLIENT Prepared statements] A statement dropped is
/// deallocated exactly once, and one prepared after it, executed and run
/// past further requests, is never deallocated in its place [PROTOCOL
/// Deallocate 'D'] [PROTOCOL Execute 'E'].
TEST_CASE("a statement dropped is deallocated once, and the next survives") {
  auto [conn, stream] = scripted({}, {
                                         test::frame("prepared-empty"),
                                         test::complete(),
                                         test::frame("prepared-empty"),
                                         test::complete(),
                                         test::complete(),
                                         test::complete(),
                                     });
  {
    const turborel::statement dropped = conn.prepare("VALUES 1");
  }
  const turborel::statement kept = conn.prepare("VALUES 2");
  static_cast<void>(conn.execute(kept));
  static_cast<void>(conn.query("COMMIT"));
  static_cast<void>(conn.execute(kept));
  CHECK(kinds_of(stream->written()) == "HPDPEQE");
}

/// Verifies: [CLIENT Prepared statements] A connection that prepares a
/// statement for each request, 3000 of them, each let go of as its request
/// ends, never holds SERVER.MAX_STATEMENTS, 1024, and so never meets TB918.
TEST_CASE("3000 statements prepared one request at a time never meet TB918") {
  LIVE_OR_SKIP();
  turborel::connection conn = test::live::trusted();
  for (std::int64_t i = 0; i < 3000; ++i) {
    const turborel::statement each = conn.prepare("VALUES CAST(? AS BIGINT) + 1");
    turborel::params values;
    values.add(i);
    REQUIRE(conn.execute(each, values).at(0).get<std::int64_t>(0) == i + 1);
  }
  for (std::int64_t i = 0; i < 1100; ++i) {
    turborel::statement first = conn.prepare("VALUES 1");
    const turborel::statement described = conn.describe(first);
    first = conn.prepare("VALUES 2");
  }
  CHECK(conn.query("VALUES 1").at(0).get<std::int64_t>(0) == 1);
}
