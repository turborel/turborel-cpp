/// @file
/// @brief Tests of a connection's session: what it asks for and is told,
/// its timeouts, cancel and Terminate, live against the run's server
/// (R-TEST-8) and over scripted streams.

#include "support/frames.hpp"
#include "support/server.hpp"
#include "support/sockets.hpp"

#include <turborel/connect.hpp>
#include <turborel/connection.hpp>
#include <turborel/error.hpp>
#include <turborel/result.hpp>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals; // NOLINT(google-build-using-namespace): chrono's literals read as the waits do.

/// A query that runs for minutes: a cross join of 100,000 rows by 100,000.
constexpr const char* slow_query = "WITH RECURSIVE T(N) AS (SELECT CAST(1 AS BIGINT) FROM (VALUES (1)) AS V(X) "
                                   "UNION ALL SELECT N + 1 FROM T WHERE N < 100000) SELECT COUNT(*) FROM T A, T B";

/// A query of 2,000 rows, more bytes than a frame sent compressed.
constexpr const char* long_query = "WITH RECURSIVE T(N) AS (SELECT CAST(1 AS BIGINT) FROM (VALUES (1)) AS V(X) "
                                   "UNION ALL SELECT N + 1 FROM T WHERE N < 2000) SELECT N FROM T";

/// The SQLCODE and SQLSTATE of what `call` throws as the driver's error.
template <typename Call>
std::string failure_of(const Call& call) {
  try {
    call();
  } catch (const turborel::error& e) {
    return std::to_string(e.sqlcode()) + " " + std::string{e.sqlstate()};
  }
  return "none";
}

/// Options asking for nothing but `capabilities`.
turborel::connect_options asking(std::initializer_list<std::string_view> capabilities) {
  turborel::connect_options options;
  options.ask_none();
  for (const std::string_view name : capabilities) {
    options.ask(name);
  }
  return options;
}

} // namespace

/// Verifies: [CLIENT What a connection asks for] A connection asks for every
/// capability but compression, and the server grants those it has, in the
/// protocol's order; an offer of none is the protocol's first form, and
/// still runs statements [PROTOCOL The Native Protocol]; a call that needs
/// a capability not granted fails before it sends anything, the connection
/// kept [PROTOCOL Capabilities].
TEST_CASE("a connection asks for every capability but compression") {
  LIVE_OR_SKIP();
  turborel::connection const every = test::live::trusted();
  const std::vector<std::string_view> granted = every.granted();
  CHECK(granted.front() == "notices");
  CHECK(every.granted(turborel::capability::declared_types));
  CHECK(every.granted(turborel::capability::parameter_modes));
  CHECK(every.granted(turborel::capability::debugger));
  CHECK(every.granted(turborel::capability::columns));
  CHECK(every.granted(turborel::capability::database));
  CHECK(every.granted(turborel::capability::role));
  CHECK(every.granted(turborel::capability::scroll));
  CHECK(every.granted(turborel::capability::range));
  CHECK_FALSE(every.granted(turborel::capability::compression));
  CHECK(granted.size() == 25);
  turborel::connection none = test::live::trusted(asking({}));
  CHECK(none.granted().empty());
  CHECK(none.query("VALUES 1").at(0).get<std::int64_t>(0) == 1);
  CHECK(failure_of([&none] { none.ping(); }) == "-919 08006");
  CHECK_FALSE(none.lost());
  CHECK(failure_of([&none] { none.reset(); }) == "-919 08006");
  CHECK(failure_of([&none] { static_cast<void>(none.query_many("VALUES 1; VALUES 2")); }) == "-919 08006");
  CHECK(none.setting("AUTHORIZATION") == std::nullopt);
}

/// Verifies: [CLIENT What a connection asks for] An offer of compression and
/// of connection attributes: the attributes are read by the server granted
/// or not, and shown in INFORMATION_SCHEMA.CONNECTION_ATTRIBUTES
/// [PROTOCOL Hello 'H']; compressed frames carry a long result both ways
/// [PROTOCOL Capabilities].
TEST_CASE("an offer of the program's own: compression and attributes") {
  LIVE_OR_SKIP();
  ZLIB_OR_SKIP();
  turborel::connect_options offer = asking({"compression"});
  offer.attribute("application", "cpp-live").compress_from(64);
  turborel::connection conn = test::live::trusted(offer);
  CHECK(conn.granted(turborel::capability::compression));
  CHECK(conn.query(long_query).size() == 2000);
  const turborel::result shown = conn.query("SELECT ATTRIBUTE_VALUE FROM INFORMATION_SCHEMA.CONNECTION_ATTRIBUTES "
                                            "WHERE ATTRIBUTE_NAME = 'application' AND ATTRIBUTE_VALUE = 'cpp-live'");
  CHECK(shown.size() == 1);
  turborel::connect_options too_many;
  CHECK(failure_of([&too_many] { too_many.attribute(std::string(65, 'n'), "v"); }) == "-919 08006");
  CHECK(failure_of([&too_many] { too_many.attribute("name", std::string(1025, 'v')); }) == "-919 08006");
  CHECK_THROWS_AS(too_many.ask(""), turborel::error);
}

/// Verifies: [PROTOCOL Status 'T'] At login the server tells each name of
/// the page's table, in its order, then the session's own settings; after
/// a statement only what it changed, which the program reads with no round
/// trip [CLIENT What the server tells].
TEST_CASE("the session's status is told at login and as it changes") {
  LIVE_OR_SKIP();
  turborel::connection conn = test::live::trusted();
  const std::vector<std::pair<std::string_view, std::string_view>> told = conn.settings();
  const std::vector<std::string_view> table{
      "SERVER_VERSION", "AUTHORIZATION", "SCHEMA", "READ_ONLY", "SERVER_READ_ONLY", "CATALOG", "OWNER",
  };
  REQUIRE(told.size() > table.size());
  for (std::size_t i = 0; i < table.size(); ++i) {
    CHECK(told.at(i).first == table.at(i));
  }
  CHECK(conn.setting("SERVER_VERSION") == conn.server());
  CHECK(conn.setting("AUTHORIZATION") == "ANN");
  CHECK(conn.setting("READ_ONLY") == "NO");
  CHECK(conn.setting("SERVER_READ_ONLY") == "NO");
  CHECK(conn.setting("OWNER") == "YES");
  CHECK_FALSE(conn.setting("CATALOG").value_or("").empty());
  CHECK(conn.setting("SESSION.TIME_ZONE").has_value());
  CHECK(conn.setting("TRANSACTION.ISOLATION").has_value());
  static_cast<void>(conn.query("SET TIME ZONE INTERVAL '+02:00' HOUR TO MINUTE"));
  CHECK(conn.setting("SESSION.TIME_ZONE") == "+02:00");
  CHECK(conn.settings().size() == told.size());
}

/// Verifies: [CLIENT Timeouts] Connecting waits 30 seconds by default, or as
/// the program says, and a wait that runs out loses the connection (SQLSTATE
/// 08006); the read timeout is none by default, set as the program says,
/// and a read that waits past it loses the connection too.
TEST_CASE("a wait that runs out loses the connection") {
  REQUIRE(turborel::connect_within == 30s);
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  turborel::mechanism trust = turborel::mechanism::trust();
  const test::sockets::silent_server quiet{{}};
  turborel::connect_options soon;
  soon.timeouts(200ms, 0ms);
  CHECK(failure_of([&] {
          static_cast<void>(
              turborel::connection::connect(turborel::target::tcp("127.0.0.1", quiet.port()), "ann", trust, soon));
        }) == "-919 08006");
  const test::sockets::silent_server ready_then_quiet{test::ready({})};
  turborel::connection conn =
      turborel::connection::connect(turborel::target::tcp("127.0.0.1", ready_then_quiet.port()), "ann", trust);
  CHECK(conn.read_timeout() == 0ms);
  conn.set_read_timeout(200ms);
  CHECK(conn.read_timeout() == 200ms);
  CHECK(failure_of([&conn] { static_cast<void>(conn.query("VALUES 1")); }) == "-919 08006");
  CHECK(conn.lost());
  CHECK_THROWS_AS(soon.timeouts(-1ms, 0ms), turborel::error);
}

/// Verifies: [CLIENT Timeouts] A stream of the program's own that bounds
/// itself is bounded by the connect timeout as it logs in, then by the
/// read timeout, which is set as a connection's; one that does not bound
/// itself waits as its maker set it, its read timeout refused.
TEST_CASE("a stream of the program's own is bounded as it says") {
  turborel::connect_options waits;
  waits.ask_none().timeouts(1500ms, 2500ms);
  auto bounding = std::make_unique<test::scripted>(test::ready({}), true);
  test::scripted const* kept = bounding.get();
  turborel::mechanism trust = turborel::mechanism::trust();
  turborel::connection conn = turborel::connection::open(std::move(bounding), "ANN", trust, waits);
  CHECK(kept->last_bound() == 2500ms);
  conn.set_read_timeout(700ms);
  CHECK(kept->last_bound() == 700ms);
  auto [unbound, stream] = test::open_scripted(test::ready({}), asking({}));
  CHECK(failure_of([&unbound] { unbound.set_read_timeout(700ms); }) == "-919 08006");
  CHECK_THROWS_AS(unbound.set_max_body(0), turborel::error);
}

/// Verifies: [PROTOCOL Cancel 'Z'] A statement cancelled from another
/// thread, by the key Ready gave over a connection of its own, fails with
/// SQLCODE -920, SQLSTATE TB920, and the connection goes on [CLIENT Running
/// statements] [PROTOCOL Ready 'R'].
TEST_CASE("a statement is cancelled from another thread") {
  LIVE_OR_SKIP();
  turborel::connection conn = test::live::trusted();
  turborel::canceller canceller = conn.make_canceller();
  std::thread cancelling{[&canceller] {
    std::this_thread::sleep_for(300ms);
    canceller.cancel();
  }};
  const std::string failed = failure_of([&conn] { static_cast<void>(conn.query(slow_query)); });
  cancelling.join();
  CHECK(failed == "-920 TB920");
  CHECK(conn.query("VALUES 1").size() == 1);
  std::thread again{[&canceller] {
    std::this_thread::sleep_for(300ms);
    canceller.cancel(5s);
  }};
  const std::string failed_again = failure_of([&conn] { static_cast<void>(conn.query(slow_query)); });
  again.join();
  CHECK(failed_again == "-920 TB920");
}

/// Verifies: [CLIENT Connecting] A connection let go of with a transaction
/// open rolls it back first, then terminates, whatever
/// SESSION.COMMIT_AT_END says: another connection finds nothing of it
/// committed, under the setting's default of ON and set ON; one with no
/// transaction open, or already lost, goes quietly [PROTOCOL Terminate 'X'].
TEST_CASE("a connection let go of rolls its transaction back") {
  LIVE_OR_SKIP();
  turborel::connection reader = test::live::trusted();
  static_cast<void>(reader.query("CREATE TABLE TL (ID INTEGER)"));
  static_cast<void>(reader.query("COMMIT"));
  {
    turborel::connection conn = test::live::trusted();
    static_cast<void>(conn.query("INSERT INTO TL VALUES (1)"));
    CHECK(conn.in_transaction());
  }
  {
    turborel::connection conn = test::live::trusted();
    static_cast<void>(conn.query("SET SESSION.COMMIT_AT_END = 'ON'"));
    static_cast<void>(conn.query("INSERT INTO TL VALUES (2)"));
  }
  {
    turborel::connection conn = test::live::trusted();
    static_cast<void>(conn.query("VALUES 1"));
    static_cast<void>(conn.query("COMMIT"));
  }
  {
    turborel::connection conn = test::live::trusted();
    static_cast<void>(conn.query("INSERT INTO TL VALUES (3)"));
    conn.terminate();
  }
  CHECK(reader.query("SELECT ID FROM TL").size() == 1);
  CHECK(reader.query("SELECT ID FROM TL").at(0).get<std::int64_t>(0) == 3);
}

/// Verifies: [PROTOCOL Terminate 'X'] Terminate ends the session, its
/// transaction committed as SESSION.COMMIT_AT_END says; a commit that fails
/// gives its failure (40002), a Notice before it read past [CLIENT
/// Connecting].
TEST_CASE("terminate commits as the session says, and tells a failing commit") {
  LIVE_OR_SKIP();
  turborel::connection conn = test::live::trusted();
  static_cast<void>(conn.query("CREATE TABLE TD (ID INTEGER, CONSTRAINT TD_POS CHECK (ID > 0) INITIALLY DEFERRED)"));
  static_cast<void>(conn.query("COMMIT"));
  static_cast<void>(conn.query("SET SESSION.COMMIT_AT_END = 'ON'"));
  static_cast<void>(conn.query("INSERT INTO TD VALUES (-1)"));
  CHECK(failure_of([&conn] { conn.terminate(); }).ends_with("40002"));
  CHECK(conn.lost());
  const test::bytes failed_commit = test::writer{}
                                        .u32(static_cast<std::uint32_t>(-913))
                                        .text("40002")
                                        .text("a deferred check failed")
                                        .u8(0)
                                        .u8(0)
                                        .u8(0)
                                        .frame('E');
  auto [scripted, stream] = test::open_scripted(test::joined({
                                                    test::ready({"notices", "status"}),
                                                    test::frame("notice"),
                                                    test::frame("status-schema"),
                                                    failed_commit,
                                                }),
                                                asking({"notices", "status"}));
  CHECK(failure_of([&scripted] { scripted.terminate(); }).ends_with("40002"));
  CHECK(stream->written().back() == std::byte{0});
}

namespace {

/// A stream that says it bounds its waits, yet cannot: the base's bound.
class unbounded final : public turborel::byte_stream {
public:
  std::optional<std::size_t> read(std::span<std::byte> into) override {
    const std::size_t count = std::min(into.size(), login_.size() - at_);
    std::copy_n(login_.begin() + static_cast<std::ptrdiff_t>(at_), count, into.begin());
    at_ += count;
    return count;
  }
  std::optional<std::size_t> write(std::span<const std::byte> octets) override { return octets.size(); }
  void close() noexcept override {}
  [[nodiscard]] bool bounds() const noexcept override { return true; }

private:
  test::bytes login_ = test::ready({});
  std::size_t at_{};
};

/// A stream whose reads fail after the login's, or whose writes fail
/// after the Hello's, or that throws as it does.
class failing final : public turborel::byte_stream {
public:
  /// What fails, and how.
  enum class fails : std::uint8_t { read, write, read_throws, write_throws };

  explicit failing(fails how) : how_{how} {}

  std::optional<std::size_t> read(std::span<std::byte> into) override {
    if (at_ == login_.size()) {
      if (how_ == fails::read_throws) {
        throw std::runtime_error{"the read broke"};
      }
      if (how_ == fails::read) {
        return std::nullopt;
      }
    }
    const std::size_t count = std::min(into.size(), login_.size() - at_);
    std::copy_n(login_.begin() + static_cast<std::ptrdiff_t>(at_), count, into.begin());
    at_ += count;
    return count;
  }

  std::optional<std::size_t> write(std::span<const std::byte> octets) override {
    if (writes_++ > 0) {
      if (how_ == fails::write_throws) {
        throw std::runtime_error{"the write broke"};
      }
      if (how_ == fails::write) {
        return std::nullopt;
      }
    }
    return octets.size();
  }

  void close() noexcept override {}

private:
  fails how_;
  test::bytes login_ = test::ready({});
  std::size_t at_{};
  int writes_{};
};

/// A connection by trust over `stream`, asking nothing.
turborel::connection over(std::unique_ptr<turborel::byte_stream> stream) {
  turborel::mechanism trust = turborel::mechanism::trust();
  return turborel::connection::open(std::move(stream), "ANN", trust, asking({}));
}

} // namespace

/// Verifies: [CLIENT Timeouts] A stream of the program's own that says it
/// bounds its waits, yet cannot, fails the connection as it logs in
/// (08006); a wait past 2^32 - 1 ms is refused as a misuse.
TEST_CASE("a stream that cannot bound its waits fails the connection") {
  CHECK(failure_of([] { static_cast<void>(over(std::make_unique<unbounded>())); }) == "-919 08006");
  auto [conn, stream] = test::open_scripted(test::ready({}), asking({}));
  CHECK(failure_of([&conn] { conn.set_read_timeout(std::chrono::hours{24 * 50}); }) == "-910 TB910");
}

/// Verifies: [CLIENT Connecting] A stream of the program's own whose read or
/// write fails, by saying so or by throwing, loses the connection
/// (08006), and what it threw is not thrown (R-RAII-2).
TEST_CASE("a stream whose read or write fails loses the connection") {
  for (const failing::fails how :
       {failing::fails::read, failing::fails::write, failing::fails::read_throws, failing::fails::write_throws}) {
    turborel::connection conn = over(std::make_unique<failing>(how));
    CHECK(failure_of([&conn] { static_cast<void>(conn.query("VALUES 1")); }) == "-919 08006");
    CHECK(conn.lost());
  }
}

/// Verifies: [CLIENT Several servers] A connection's server is read-only as
/// SERVER_READ_ONLY last told it; one that tells it not is asked by
/// INFORMATION_SCHEMA.REPLICAS, and one that lists not itself is of a role
/// the session cannot see.
TEST_CASE("a server's role is told or asked") {
  auto [replica, replica_stream] = test::open_scripted(
      test::joined({test::frame("status-server-read-only"), test::ready({"status"})}), asking({"status"}));
  CHECK(replica.role() == turborel::server_role::read_only);
  auto [unseen, unseen_stream] = test::open_scripted(test::joined({
                                                         test::ready({}),
                                                         test::frame("description-character"),
                                                         test::frame("rows-none"),
                                                         test::frame("complete"),
                                                     }),
                                                     asking({}));
  CHECK(unseen.role() == turborel::server_role::unknown);
  CHECK_FALSE(unseen.autocommit());
}

/// Verifies: [PROTOCOL Cancel 'Z'] A cancel whose server cannot be reached
/// fails with why (08006), the connection it would cancel kept.
TEST_CASE("a cancel that cannot reach its server fails") {
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  std::optional<test::sockets::silent_server> quiet{std::in_place, test::ready({})};
  turborel::mechanism trust = turborel::mechanism::trust();
  turborel::connection conn =
      turborel::connection::connect(turborel::target::tcp("127.0.0.1", quiet->port()), "ann", trust, asking({}));
  turborel::canceller canceller = conn.make_canceller();
  quiet.reset();
  CHECK(failure_of([&canceller] { canceller.cancel(); }).ends_with("08006"));
  CHECK(failure_of([&canceller] { canceller.cancel(200ms); }).ends_with("08006"));
}

/// Verifies: [CLIENT Connecting] A connection is opened by a URI, as
/// settings of it connect.
TEST_CASE("a connection is opened by a URI") {
  LIVE_OR_SKIP();
  turborel::connection const conn =
      turborel::connection::open("turborel://ann@127.0.0.1:" + std::to_string(test::live::port) + "/?tls_mode=disable");
  CHECK(conn.authorization() == "ANN");
  CHECK(failure_of([] { static_cast<void>(turborel::connection::open("other://ann@127.0.0.1")); }) == "-919 08001");
}

/// Verifies: [PROTOCOL Errors and notices] A commit in doubt, SQLSTATE 08007
/// (SQLCODE -922), is given whole as the server told it and never sent
/// again: the COMMIT goes once, the connection is lost, as of class 08,
/// and the next call fails at once, sending nothing, with no COMMIT or
/// transaction replayed on the driver's own.
TEST_CASE("a commit in doubt is given whole, never sent again") {
  const test::bytes in_doubt = test::writer{}
                                   .u32(static_cast<std::uint32_t>(-922))
                                   .text("08007")
                                   .text("the commit's outcome is not known")
                                   .u8(0)
                                   .u8(0)
                                   .u8(0)
                                   .frame('E');
  auto [conn, stream] = test::open_scripted(test::joined({test::ready({}), in_doubt, in_doubt}), asking({}));
  const std::size_t hello = stream->written().size();
  std::optional<turborel::failure> doubt;
  try {
    static_cast<void>(conn.query("COMMIT"));
  } catch (const turborel::error& e) {
    doubt = e.details();
  }
  REQUIRE(doubt.has_value());
  CHECK(doubt->sqlcode == -922);
  CHECK(doubt->sqlstate == "08007");
  CHECK(doubt->message == "the commit's outcome is not known");
  CHECK(conn.lost());
  const test::bytes& written = stream->written();
  const std::size_t once = written.size();
  REQUIRE(once > hello + 5);
  CHECK(static_cast<char>(written.at(hello)) == 'Q');
  std::uint32_t length = 0;
  for (std::size_t i = 0; i < 4; ++i) {
    length |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(written.at(hello + 1 + i))) << (8U * i);
  }
  CHECK(once == hello + 5 + length);
  CHECK_THROWS_AS(conn.query("VALUES 1"), turborel::error);
  CHECK(stream->written().size() == once);
}

namespace {

/// An Error of `sqlcode`, `sqlstate` and `message`, a transaction still
/// active after it if `active`, of no tail.
test::bytes error_of(std::int32_t sqlcode, std::string_view sqlstate, std::string_view message, bool active) {
  return test::writer{}
      .u32(static_cast<std::uint32_t>(sqlcode))
      .text(sqlstate)
      .text(message)
      .u8(0)
      .u8(0)
      .u8(active ? 1 : 0)
      .frame('E');
}

/// What a failure the server sent left of the connection.
struct left {
  /// The failure as given, its SQLCODE and SQLSTATE.
  std::string given;
  /// Whether the connection was lost.
  bool lost;
  /// Whether a transaction was still active.
  bool active;
  /// Whether the next call sent nothing.
  bool next_sent_nothing;
};

/// A statement answered by `error`, and what it left.
left after(const test::bytes& error) {
  auto [conn, stream] = test::open_scripted(test::joined({test::ready({}), error, test::frame("complete")}),
                                            turborel::connect_options{}.ask_none());
  const std::string given = failure_of([&conn] { static_cast<void>(conn.query("UPDATE T SET K = 1")); });
  const bool lost = conn.lost();
  const bool active = conn.in_transaction();
  const std::size_t before = stream->written().size();
  static_cast<void>(failure_of([&conn] { static_cast<void>(conn.query("VALUES 1")); }));
  return left{.given = given, .lost = lost, .active = active, .next_sent_nothing = stream->written().size() == before};
}

} // namespace

/// Verifies: [PROTOCOL Errors and notices] Each failure is given whole, as
/// the server sent it, and never run again on the driver's own: TBS01 and
/// TBR04 (SQLCODE -917), a database that serves nothing, lose the
/// connection, nothing sent on it after; class 40 ends the transaction,
/// the connection kept; TB911 undoes the statement alone, the transaction
/// going on; TB918, TB910, TB912, TB914, TB915 and TB916 keep the
/// connection; class 25 leaves the transaction as the Error's active flag
/// says; class 28 with SQLCODE -919, as of the session's user dropped
/// (28000), ends the connection; a statement's class 28 of another SQLCODE
/// keeps it, as 28T02 (-104) and the 28000 of SET SESSION AUTHORIZATION
/// do (Turborel's decision 3720), as does 53100 on a statement.
TEST_CASE("each failure leaves the connection and transaction as it says") {
  for (const std::string_view gone : {"TBS01", "TBR04"}) {
    CAPTURE(gone);
    const left fenced = after(error_of(-917, gone, "the database serves nothing", false));
    CHECK(fenced.given == "-917 " + std::string{gone});
    CHECK(fenced.lost);
    CHECK(fenced.next_sent_nothing);
  }
  for (const std::string_view rolled_back : {"40000", "40001", "40002"}) {
    CAPTURE(rolled_back);
    const left ended = after(error_of(-913, rolled_back, "the transaction was rolled back", false));
    CHECK(ended.given == "-913 " + std::string{rolled_back});
    CHECK_FALSE(ended.lost);
    CHECK_FALSE(ended.active);
  }
  const left conflict = after(error_of(-911, "TB911", "the statement was undone", true));
  CHECK(conflict.given == "-911 TB911");
  CHECK_FALSE(conflict.lost);
  CHECK(conflict.active);
  for (const auto& [sqlcode, sqlstate] : std::vector<std::pair<std::int32_t, std::string_view>>{
           {-918, "TB918"},
           {-910, "TB910"},
           {-912, "TB912"},
           {-914, "TB914"},
           {-915, "TB915"},
           {-916, "TB916"},
       }) {
    CAPTURE(sqlstate);
    const left kept = after(error_of(sqlcode, sqlstate, "the statement failed", true));
    CHECK(kept.given == std::to_string(sqlcode) + " " + std::string{sqlstate});
    CHECK_FALSE(kept.lost);
    CHECK(kept.active);
  }
  const left read_only = after(error_of(-917, "25006", "the transaction is read-only", true));
  CHECK_FALSE(read_only.lost);
  CHECK(read_only.active);
  const left no_transaction = after(error_of(-917, "25000", "no transaction", false));
  CHECK_FALSE(no_transaction.lost);
  CHECK_FALSE(no_transaction.active);
  const left other_ranges = after(error_of(-104, "28T02", "the node's certificate binds other ranges", true));
  CHECK(other_ranges.given == "-104 28T02");
  CHECK_FALSE(other_ranges.lost);
  CHECK_FALSE(other_ranges.next_sent_nothing);
  const left not_set = after(error_of(-104, "28000", "CLERK is a role's name", true));
  CHECK(not_set.given == "-104 28000");
  CHECK_FALSE(not_set.lost);
  CHECK_FALSE(not_set.next_sent_nothing);
  const left dropped = after(error_of(-919, "28000", "the user was dropped", false));
  CHECK(dropped.given == "-919 28000");
  CHECK(dropped.lost);
  CHECK(dropped.next_sent_nothing);
  const left full = after(error_of(-918, "53100", "the database waits for room", true));
  CHECK(full.given == "-918 53100");
  CHECK_FALSE(full.lost);
}

/// Verifies: [PROTOCOL ChangeUser 'U'] A ChangeUser refused fails the
/// connection, whatever the refusal's SQLSTATE: of class 28, 0P000 for a
/// role, or any other; nothing is sent on it after.
TEST_CASE("a ChangeUser refused fails the connection, whatever its SQLSTATE") {
  for (const auto& [sqlcode, sqlstate] : std::vector<std::pair<std::int32_t, std::string_view>>{
           {-919, "28000"},
           {-104, "0P000"},
           {-104, "42000"},
       }) {
    CAPTURE(sqlstate);
    auto [conn, stream] =
        test::open_scripted(test::joined({
                                test::ready({"change-user"}),
                                error_of(sqlcode, sqlstate, "the change of user is refused", false),
                            }),
                            turborel::connect_options{}.ask_none().ask(turborel::capability::change_user));
    turborel::mechanism trust = turborel::mechanism::trust();
    CHECK(failure_of([&conn, &trust] { conn.change_user("BOB", trust); }) ==
          std::to_string(sqlcode) + " " + std::string{sqlstate});
    CHECK(conn.lost());
    const std::size_t before = stream->written().size();
    CHECK_THROWS_AS(conn.query("VALUES 1"), turborel::error);
    CHECK(stream->written().size() == before);
  }
}
