/// @file
/// @brief What a connection says as it signs in, and how it is refused, as
/// Turborel 0.1.0 has them: the database and the role it names, a default
/// role passed over, a refusal before Hello, 08T01 never retried, TLS 1.3
/// alone unless told and its key exchange, and a certificate held in
/// memory [CLIENT Connecting] [PROTOCOL Opening a connection].

#include "support/frames.hpp"
#include "support/server.hpp"
#include "support/sockets.hpp"

#include <turborel/connect.hpp>
#include <turborel/connection.hpp>
#include <turborel/error.hpp>
#include <turborel/result.hpp>
#include <turborel/settings.hpp>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

/// Options asking for `capabilities` alone.
turborel::connect_options asking(std::initializer_list<std::string_view> capabilities) {
  turborel::connect_options options;
  options.ask_none();
  for (const std::string_view name : capabilities) {
    options.ask(name);
  }
  return options;
}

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

/// The message of what `call` threw, or none.
template <typename Call>
std::string message_of(const Call& call) {
  try {
    call();
  } catch (const turborel::error& e) {
    return std::string{e.message()};
  }
  return {};
}

/// Whether the client wrote the sample `name` at `at`.
bool wrote_at(const test::bytes& written, std::size_t at, const std::string& name) {
  const test::bytes& sample = test::frame(name);
  return written.size() >= at + sample.size() &&
         std::equal(sample.begin(), sample.end(), written.begin() + static_cast<std::ptrdiff_t>(at));
}

/// An Error of `sqlcode`, `sqlstate` and `message`, of no tail.
test::bytes error_frame(std::int32_t sqlcode, std::string_view sqlstate, std::string_view message) {
  return test::writer{}
      .u32(static_cast<std::uint32_t>(sqlcode))
      .text(sqlstate)
      .text(message)
      .u8(0)
      .u8(0)
      .u8(0)
      .frame('E');
}

/// The text of the server directory's file `name`.
std::string file_text(const std::string& name) {
  const std::ifstream in{test::live::path(name)};
  std::ostringstream read;
  read << in.rdbuf();
  return read.str();
}

/// The live server's TCP address, as a URI's host gives it.
std::string server_at() { return "127.0.0.1:" + std::to_string(test::live::port); }

/// The one value of a query's one row, as text.
std::string value_of(turborel::connection& conn, const std::string& sql) {
  return std::string{conn.query(sql).at(0).at(0).text()};
}

} // namespace

/// Verifies: [PROTOCOL Hello 'H'] A database and a role named go in Hello's
/// tails 21 and 22, granted or not, and a role in ChangeUser's tail 22
/// with `role` granted, each written as its sample is; a role named for
/// ChangeUser without `role` granted is refused before anything is sent
/// (SQLSTATE 08006), the connection kept [PROTOCOL The tail] [PROTOCOL
/// ChangeUser 'U'] [PROTOCOL Capabilities] [PROTOCOL Sample frames].
TEST_CASE("a database and a role are written as the samples are") {
  turborel::connect_options sales = asking({});
  sales.database("SALES");
  auto [by_database, database_stream] = test::open_scripted(test::ready({}), sales);
  CHECK(wrote_at(database_stream->written(), 0, "hello-database"));
  turborel::connect_options clerk = asking({});
  clerk.role("CLERK");
  auto [by_role, role_stream] = test::open_scripted(test::ready({}), clerk);
  CHECK(wrote_at(role_stream->written(), 0, "hello-role"));
  auto [changed, stream] =
      test::open_scripted(test::joined({test::ready({"change-user", "role"}), test::ready({"change-user", "role"})}),
                          asking({"change-user", "role"}));
  const std::size_t at = stream->written().size();
  turborel::mechanism secret = turborel::mechanism::password("secret");
  changed.change_user("BOB", secret, "CLERK");
  CHECK(wrote_at(stream->written(), at, "change-user-role"));
  auto [unasked, written] = test::open_scripted(test::ready({"change-user"}), asking({"change-user"}));
  const std::size_t before = written->written().size();
  CHECK(failure_of([&unasked, &secret] { unasked.change_user("BOB", secret, "CLERK"); }) == "-919 08006");
  CHECK(written->written().size() == before);
  CHECK_FALSE(unasked.lost());
}

/// Verifies: [PROTOCOL Opening a connection] SQLSTATE 08T01, in place of
/// Ready or in reply to a session's next request, is given whole, as the
/// server told it, and never retried; a refusal before Hello, one Error of
/// no tail, is read and given, though Hello may not have been written; a
/// Notice before Ready, as 01T03 of a default role passed over, is kept
/// [PROTOCOL Errors and notices] [PROTOCOL A refusal before Hello]
/// [PROTOCOL A refusal not to be retried]; the server of the test's own
/// ends the connection as the server does, its side shut down after its
/// Error, and the Error is read before the end [PROTOCOL The end of a
/// connection].
TEST_CASE("a refusal not to be retried, or before Hello, is given whole") {
  const test::bytes held = error_frame(-919, "08T01", "the database is held for maintenance");
  CHECK(failure_of([&held] { static_cast<void>(test::open_scripted(held)); }) == "-919 08T01");
  CHECK(message_of([&held] { static_cast<void>(test::open_scripted(held)); }) ==
        "the database is held for maintenance");
  auto [conn, stream] = test::open_scripted(test::joined({test::ready({}), held}));
  CHECK(failure_of([&conn] { static_cast<void>(conn.query("VALUES 1")); }) == "-919 08T01");
  if (test::sockets::available()) {
    const test::sockets::refusing_server full{error_frame(-919, "08004", "too many connections")};
    turborel::mechanism trust = turborel::mechanism::trust();
    const turborel::target refusing = turborel::target::tcp("127.0.0.1", full.port());
    CHECK(failure_of([&] { static_cast<void>(turborel::connection::connect(refusing, "ann", trust)); }) ==
          "-919 08004");
  }
  const test::bytes passed_over =
      test::writer{}.text("01T03").text("the default role AUDITOR was passed over").frame('N');
  auto [noticed, told] =
      test::open_scripted(test::joined({passed_over, test::ready({"notices"})}), asking({"notices"}));
  REQUIRE_FALSE(noticed.notices().empty());
  CHECK(noticed.notices().front().sqlstate == "01T03");
}

/// Verifies: [CLIENT Several servers] A refusal of 08T01 ends the
/// connecting at once, as the server told it, the host after it never
/// tried [PROTOCOL A refusal not to be retried].
TEST_CASE("08T01 ends the connecting, no host after it tried") {
  LIVE_OR_SKIP();
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  const test::sockets::refusing_server held{error_frame(-919, "08T01", "held for maintenance")};
  const std::string uri =
      "turborel://ann@127.0.0.1:" + std::to_string(held.port()) + "," + server_at() + "/?tls_mode=disable";
  CHECK(failure_of([&uri] { static_cast<void>(turborel::settings::from_uri(uri).connect()); }) == "-919 08T01");
}

/// Verifies: [PROTOCOL Hello 'H'] A database of none signs in to the
/// server's default; one the server does not serve is refused before the
/// user is proved (08004); a role named is set as SET ROLE would, set again by a Reset,
/// one granted neither to the user nor to PUBLIC refusing the login
/// (0P000), one granted no more refusing a Reset; a ChangeUser naming a
/// role sets it for the new user, a Reset setting it again, one not
/// granted ending the connection, one naming none beginning with the new
/// user's default role, not Hello's; a default role passed over is told
/// by Notice 01T03 before Ready, and again after a Reset [PROTOCOL ChangeUser 'U'] [PROTOCOL Reset 'W']
/// [PROTOCOL Opening a connection] [PROTOCOL Capabilities].
TEST_CASE("a connection names its database and its role") {
  LIVE_OR_SKIP();
  test::live::once("CREATE ROLE CLERK");
  test::live::once("GRANT CLERK TO PUBLIC");
  const turborel::connection plain = test::live::trusted();
  CHECK(plain.granted(turborel::capability::database));
  CHECK(plain.granted(turborel::capability::role));
  turborel::connect_options named;
  named.database("").role("CLERK");
  turborel::connection clerk = test::live::trusted(named);
  CHECK(value_of(clerk, "VALUES CURRENT_ROLE") == "CLERK");
  clerk.reset();
  CHECK(value_of(clerk, "VALUES CURRENT_ROLE") == "CLERK");
  turborel::connect_options nowhere;
  nowhere.database("NO_SUCH_DATABASE");
  CHECK(failure_of([&nowhere] { static_cast<void>(test::live::trusted(nowhere)); }).ends_with("08004"));
  turborel::connect_options stranger;
  stranger.role("NO_SUCH_ROLE");
  CHECK(failure_of([&stranger] { static_cast<void>(test::live::trusted(stranger)); }) == "-104 0P000");
  test::live::user("BOB", "bob secret");
  turborel::mechanism trust = turborel::mechanism::trust();
  turborel::connection changing = test::live::trusted();
  changing.change_user("bob", trust, "CLERK");
  CHECK(value_of(changing, "VALUES CURRENT_ROLE") == "CLERK");
  changing.reset();
  CHECK(value_of(changing, "VALUES CURRENT_ROLE") == "CLERK");
  turborel::connection hello_role = test::live::trusted(named);
  hello_role.change_user("bob", trust);
  CHECK(value_of(hello_role, "VALUES COALESCE(CURRENT_ROLE, 'NONE')") != "CLERK");
  CHECK(failure_of([&changing, &trust] { changing.change_user("bob", trust, "NO_SUCH_ROLE"); }).ends_with("0P000"));
  CHECK(changing.lost());
  test::live::once("CREATE ROLE AUDITOR");
  test::live::user("CAROL", "carol secret");
  test::live::once("GRANT AUDITOR TO CAROL");
  test::live::once("ALTER USER CAROL DEFAULT ROLE AUDITOR");
  test::live::once("REVOKE AUDITOR FROM CAROL RESTRICT");
  turborel::connection carol = turborel::connection::connect(test::live::tcp(), "carol", trust);
  const auto passed_over = [](const turborel::failure& notice) { return notice.sqlstate == "01T03"; };
  CHECK(std::ranges::any_of(carol.notices(), passed_over));
  carol.clear_notices();
  carol.reset();
  CHECK(std::ranges::any_of(carol.notices(), passed_over));
  test::live::once("CREATE ROLE DESK");
  test::live::once("GRANT DESK TO BOB");
  turborel::connect_options desk;
  desk.role("DESK");
  turborel::connection at_desk = turborel::connection::connect(test::live::tcp(), "bob", trust, desk);
  CHECK(value_of(at_desk, "VALUES CURRENT_ROLE") == "DESK");
  test::live::once("REVOKE DESK FROM BOB RESTRICT");
  CHECK(failure_of([&at_desk] { at_desk.reset(); }).ends_with("0P000"));
  CHECK(at_desk.lost());
}

/// Verifies: [CLIENT Connecting] TLS 1.3 alone unless told, 1.2 too where
/// it is; the key exchange groups offered as told, a name no group has or
/// a version of neither refused before any connection (08001); a client
/// certificate and key held in memory presented in place of files', by
/// TLS settings and by connection settings, a second presented replacing
/// the first for the connections made after [CLIENT Versions and key
/// exchange] [CLIENT A certificate held in memory].
TEST_CASE("TLS versions, key exchange and a certificate held in memory") {
  CERTIFIED_OR_SKIP();
  test::live::once(test::live::certificates_too);
  turborel::mechanism password = turborel::mechanism::password(test::live::password);
  turborel::tls x25519 = test::live::tls();
  x25519.key_exchange("X25519");
  const turborel::target by_x25519 =
      turborel::target::over_tls("127.0.0.1", test::live::port, x25519, std::string{"localhost"});
  CHECK(turborel::connection::connect(by_x25519, "ann", password).authorization() == "ANN");
  turborel::tls bad = test::live::tls();
  CHECK(failure_of([&bad] { bad.key_exchange("NO_SUCH_GROUP"); }).ends_with("08001"));
  CHECK(failure_of([&bad] { bad.least_version("1.1"); }).ends_with("08001"));
  bad.least_version("1.2");
  const std::string chain = file_text("client.pem");
  const std::string key = file_text("client.key");
  turborel::tls held = test::live::tls();
  held.present_pem(chain, key);
  turborel::mechanism certificate = turborel::mechanism::certificate();
  const turborel::target by_memory =
      turborel::target::over_tls("127.0.0.1", test::live::port, held, std::string{"localhost"});
  CHECK(turborel::connection::connect(by_memory, "ann", certificate).authorization() == "ANN");
  turborel::settings settings = turborel::settings::from_uri(
      "turborel://ann@localhost:" + std::to_string(test::live::port) +
      "/?tls_mode=verify-full&tls_least_version=1.3&tls_key_exchange=X25519,SECP256R1&tls_roots=" +
      test::live::path("ca.pem"));
  CHECK(settings.get("tls_least_version") == "1.3");
  settings.present_pem("no certificate", "no key");
  CHECK_THROWS_AS(settings.connect(), turborel::error);
  settings.present_pem(chain, key);
  CHECK(settings.connect().authorization() == "ANN");
}

/// Verifies: [CLIENT The connection URI] A URI's path names the database,
/// percent-encoded, as the setting `database` does, and `role` the role;
/// TURBOREL_DATABASE and TURBOREL_ROLE give them from the environment
/// [CLIENT Where settings come from].
TEST_CASE("the database and the role come by URI, setting and environment") {
  LIVE_OR_SKIP();
  test::live::once("CREATE ROLE CLERK");
  test::live::once("GRANT CLERK TO PUBLIC");
  const turborel::settings by_path =
      turborel::settings::from_uri("turborel://ann@" + server_at() + "/NO%5FSUCH?tls_mode=disable");
  CHECK(by_path.get("database") == "NO_SUCH");
  CHECK(failure_of([&by_path] { static_cast<void>(by_path.connect()); }).ends_with("08004"));
  const turborel::settings by_uri =
      turborel::settings::from_uri("turborel://ann@" + server_at() + "/?tls_mode=disable&role=CLERK");
  CHECK(by_uri.get("role") == "CLERK");
  turborel::connection conn = by_uri.connect();
  CHECK(value_of(conn, "VALUES CURRENT_ROLE") == "CLERK");
  CHECK_FALSE(
      turborel::settings::from_uri("turborel://ann@" + server_at() + "/?tls_mode=disable").get("database").has_value());
  turborel::options layer;
  layer.set("host", "127.0.0.1").set("port", std::to_string(test::live::port)).set("user", "ann");
  const turborel::settings from_environment =
      turborel::settings::resolve(layer, [](std::string_view name) -> std::optional<std::string> {
        if (name == "TURBOREL_DATABASE") {
          return std::string{"SALES"};
        }
        if (name == "TURBOREL_ROLE") {
          return std::string{"CLERK"};
        }
        return std::nullopt;
      });
  CHECK(from_environment.get("database") == "SALES");
  CHECK(from_environment.get("role") == "CLERK");
}

namespace {

/// What `stream` reads until its end, or until it fails.
test::bytes read_to_end(turborel::byte_stream& stream) {
  test::bytes read;
  std::array<std::byte, 4096> chunk{};
  for (;;) {
    const std::optional<std::size_t> got = stream.read(chunk);
    if (!got || *got == 0) {
      return read;
    }
    const std::span<const std::byte> came = std::span{chunk}.first(*got);
    read.insert(read.end(), came.begin(), came.end());
  }
}

/// Reads frames from `stream` until a whole one of `kind` has come;
/// whether it did before the end.
bool read_until(turborel::byte_stream& stream, char kind) {
  test::bytes held;
  std::array<std::byte, 4096> chunk{};
  for (;;) {
    while (held.size() >= 5) {
      std::uint32_t length = 0;
      for (std::size_t i = 0; i < 4; ++i) {
        length |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(held.at(1 + i))) << (8U * i);
      }
      if (held.size() < 5 + std::size_t{length}) {
        break;
      }
      if (static_cast<char>(held.front()) == kind) {
        return true;
      }
      held.erase(held.begin(), held.begin() + static_cast<std::ptrdiff_t>(5 + std::size_t{length}));
    }
    const std::optional<std::size_t> got = stream.read(chunk);
    if (!got || *got == 0) {
      return false;
    }
    const std::span<const std::byte> came = std::span{chunk}.first(*got);
    held.insert(held.end(), came.begin(), came.end());
  }
}

} // namespace

/// Verifies: [PROTOCOL The end of a connection] Terminate with requests
/// pipelined behind it: the server ends the session at the Terminate and
/// answers none after it, so what is read after it is the end of the
/// stream alone, the Terminate not failing. The driver's API sends nothing
/// behind a Terminate, so the test writes the frames itself, Hello then
/// Terminate and two Queries in one write [PROTOCOL Terminate 'X'].
TEST_CASE("requests pipelined behind a Terminate are not answered") {
  LIVE_OR_SKIP();
  if (!test::sockets::available()) {
    SKIP("no sockets of the test's own on this platform");
  }
  const std::unique_ptr<turborel::byte_stream> raw = test::sockets::tcp(test::live::port);
  REQUIRE(raw != nullptr);
  const std::string hello_name{"hello-ping"};
  const test::bytes& hello = test::frame(hello_name);
  REQUIRE(raw->write(hello) == hello.size());
  REQUIRE(read_until(*raw, 'R'));
  const test::bytes behind = test::joined({test::frame("terminate"), test::frame("query"), test::frame("query")});
  REQUIRE(raw->write(behind) == behind.size());
  CHECK(read_to_end(*raw).empty());
  raw->close();
}

/// Verifies: [PROTOCOL The end of a connection] A server that takes TCP
/// over TLS alone refuses a client in the clear before Hello with one
/// Error, which the driver reads before the end of the stream and gives,
/// SQLSTATE 08004 [PROTOCOL A refusal before Hello].
TEST_CASE("a server of TLS alone refuses a client in the clear") {
  CERTIFIED_OR_SKIP();
  const std::optional<std::uint16_t> port = test::live::tls_alone_port();
  if (!port) {
    SKIP("no server taking TLS alone could be started");
  }
  turborel::mechanism trust = turborel::mechanism::trust();
  const turborel::target clear = turborel::target::tcp("127.0.0.1", *port);
  CHECK(failure_of([&] { static_cast<void>(turborel::connection::connect(clear, "ann", trust)); }).ends_with("08004"));
  CHECK_FALSE(message_of([&] { static_cast<void>(turborel::connection::connect(clear, "ann", trust)); }).empty());
}

/// Verifies: [CLIENT TLS by mode] `verify-full` is the mode unless one is
/// named, and a connection it refuses says what to do, trust the authority
/// by `tls_roots` or name a weaker `tls_mode`; with the run's authority
/// trusted it connects; settings naming only a Unix socket connect with no
/// authority named, as a socket uses no TLS. Channel binding is `require`
/// for SCRAM over TLS
/// that `verify-ca` or `verify-full` verifies, else `prefer` [CLIENT Where
/// settings come from].
TEST_CASE("verify-full is the default, and its refusal says what to do") {
  CERTIFIED_OR_SKIP();
  const std::string bare = "turborel://ann@localhost:" + std::to_string(test::live::port) + "/";
  const turborel::settings defaults = turborel::settings::from_uri(bare);
  CHECK(defaults.tls_mode() == turborel::tls_mode::verify_full);
  CHECK(defaults.channel_binding() == turborel::channel_binding::require);
  CHECK(turborel::settings::from_uri(bare + "?tls_mode=verify-ca").channel_binding() ==
        turborel::channel_binding::require);
  CHECK(turborel::settings::from_uri(bare + "?tls_mode=require").channel_binding() ==
        turborel::channel_binding::prefer);
  const std::string refused = message_of([&defaults] { static_cast<void>(defaults.connect()); });
  CHECK(refused.find("tls_roots") != std::string::npos);
  CHECK(refused.find("tls_mode") != std::string::npos);
  const turborel::settings trusting = turborel::settings::from_uri(bare + "?tls_roots=" + test::live::path("ca.pem"));
  CHECK(trusting.connect().authorization() == "ANN");
  if (test::sockets::available()) {
    turborel::options local;
    local.set(turborel::setting::user, "ann").set(turborel::setting::host, test::live::path("turborel.sock"));
    CHECK(turborel::settings::resolve(local).connect().authorization() == "ANN");
  }
}

/// Verifies: [CLIENT Several servers] A round of the hosts that kept none,
/// one refusing with 08T02 as its database is opened again in place, or
/// as a replica's database made anew awaits its group's state, is made
/// again after a wait, each wait twice the one before, until a round
/// keeps one; with `connect_timeout=0` no round is made again, and past the
/// connect timeout from the first round the refusal is given (SQLSTATE
/// 08T02) [PROTOCOL Errors and notices].
TEST_CASE("a login refused while the database reopens is tried again") {
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  const test::bytes reopening = error_frame(-919, "08T02", "the database is being opened again");
  const auto uri_to = [](std::uint16_t port, std::string_view timeout) {
    return "turborel://ann@127.0.0.1:" + std::to_string(port) +
           "/?tls_mode=disable&connect_timeout=" + std::string{timeout};
  };
  {
    const test::sockets::reopening_server twice{2, reopening, test::ready({})};
    const turborel::connection conn = turborel::settings::from_uri(uri_to(twice.port(), "10")).connect();
    CHECK(conn.authorization() == "ANN");
    CHECK(twice.accepted() == 3);
  }
  {
    const test::sockets::reopening_server once{1, reopening, test::ready({})};
    const std::string uri = uri_to(once.port(), "0");
    CHECK(failure_of([&uri] { static_cast<void>(turborel::settings::from_uri(uri).connect()); }).ends_with("08T02"));
    CHECK(once.accepted() == 1);
  }
  {
    const test::sockets::reopening_server always{1000, reopening, test::ready({})};
    const std::string uri = uri_to(always.port(), "1");
    const auto began = std::chrono::steady_clock::now();
    CHECK(failure_of([&uri] { static_cast<void>(turborel::settings::from_uri(uri).connect()); }).ends_with("08T02"));
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{5});
    CHECK(always.accepted() > 1);
  }
}

/// Verifies: [CLIENT Several servers] A server that answers TBS01, its
/// database fenced, or TBR04, a member removed from its group, is passed
/// for the next host, as one gone, and sent nothing more
/// [PROTOCOL Errors and notices].
TEST_CASE("a server whose database serves nothing is passed for the next") {
  LIVE_OR_SKIP();
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  for (const std::string_view gone : {"TBS01", "TBR04"}) {
    CAPTURE(gone);
    const test::sockets::refusing_server fenced{error_frame(-917, gone, "the database serves nothing")};
    const std::string uri =
        "turborel://ann@127.0.0.1:" + std::to_string(fenced.port()) + "," + server_at() + "/?tls_mode=disable";
    CHECK(turborel::settings::from_uri(uri).connect().authorization() == "ANN");
  }
}

/// Verifies: [CLIENT Several servers] A login refused with 53100, the
/// database waiting for room under its STORAGE.MAX_BYTES, is no moment's
/// wait: the host is passed for the next, and no round of the hosts is
/// made again for it [PROTOCOL Errors and notices].
TEST_CASE("a login refused for want of room passes to the next host") {
  LIVE_OR_SKIP();
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  const test::bytes no_room = error_frame(-918, "53100", "the database waits for room under STORAGE.MAX_BYTES");
  {
    const test::sockets::reopening_server full{1000, no_room, test::ready({})};
    const std::string uri = "turborel://ann@127.0.0.1:" + std::to_string(full.port()) + "," + server_at() +
                            "/?tls_mode=disable&connect_timeout=5";
    CHECK(turborel::settings::from_uri(uri).connect().authorization() == "ANN");
    CHECK(full.accepted() == 1);
  }
  const test::sockets::reopening_server alone{1000, no_room, test::ready({})};
  const std::string uri =
      "turborel://ann@127.0.0.1:" + std::to_string(alone.port()) + "/?tls_mode=disable&connect_timeout=5";
  CHECK(failure_of([&uri] { static_cast<void>(turborel::settings::from_uri(uri).connect()); }).ends_with("53100"));
  CHECK(alone.accepted() == 1);
}
