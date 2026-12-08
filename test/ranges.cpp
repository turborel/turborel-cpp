/// @file
/// @brief A cluster's ranges as a connection meets them: every Hello asks
/// for `range`, the setting `range` sent as Hello's attribute, a refusal
/// of 08T03 followed to the node that writes the range, 08T05 of a node
/// with no default range passed for the next host as any refusal, and
/// 25007 of a transaction over ranges given as the server told it
/// (Turborel's RULES.md D3610, D3619) [CLIENT Several servers] [CLIENT
/// Where settings come from] [PROTOCOL Capabilities].

#include "support/frames.hpp"
#include "support/server.hpp"
#include "support/sockets.hpp"

#include <turborel/connect.hpp>
#include <turborel/connection.hpp>
#include <turborel/error.hpp>
#include <turborel/settings.hpp>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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

/// An Error of `sqlstate`, SQLCODE -919, its detail, tag 8, `detail` if
/// any, and its message `message`.
test::bytes refusal(std::string_view sqlstate, std::optional<std::string_view> detail = std::nullopt,
                    std::string_view message = "refused") {
  test::writer body;
  body.u32(static_cast<std::uint32_t>(-919)).text(sqlstate).text(message).u8(0).u8(0).u8(0);
  if (detail) {
    body.u8(8).text(*detail);
  }
  return body.frame('E');
}

/// What a Hello asks and carries.
struct hello {
  /// The capabilities it asks for.
  std::vector<std::string> capabilities;
  /// Its attributes, by name and value.
  std::vector<std::pair<std::string, std::string>> attributes;
};

/// Reads Hello's fields from the bytes a client wrote first [PROTOCOL
/// Hello 'H'] [PROTOCOL The tail].
class hello_reader {
public:
  explicit hello_reader(test::bytes written) : written_{std::move(written)} {}

  /// The Hello; none if the bytes are not one.
  std::optional<hello> read() {
    if (written_.size() < 5 || static_cast<char>(written_.front()) != 'H') {
      return std::nullopt;
    }
    at_ = 1;
    const std::size_t end = 5 + std::size_t{u32()};
    if (end > written_.size()) {
      return std::nullopt;
    }
    hello read;
    static_cast<void>(u32());
    static_cast<void>(text());
    static_cast<void>(text());
    static_cast<void>(text());
    for (std::uint32_t n = u32(); n > 0; --n) {
      read.capabilities.push_back(text());
    }
    while (at_ < end) {
      const std::uint8_t tag = u8();
      if (tag == 1) {
        for (std::uint32_t n = u32(); n > 0; --n) {
          std::string name = text();
          read.attributes.emplace_back(std::move(name), text());
        }
      } else {
        static_cast<void>(text());
      }
    }
    return read;
  }

private:
  std::uint8_t u8() { return std::to_integer<std::uint8_t>(written_.at(at_++)); }

  std::uint32_t u32() {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) {
      value |= static_cast<std::uint32_t>(u8()) << (8U * i);
    }
    return value;
  }

  std::string text() {
    const std::size_t length = u32();
    std::string read;
    for (std::size_t i = 0; i < length; ++i) {
      read.push_back(static_cast<char>(u8()));
    }
    return read;
  }

  test::bytes written_;
  std::size_t at_{};
};

/// Whether `asked` asks for `range`.
bool asks_range(const hello& asked) {
  return std::ranges::find(asked.capabilities, std::string{turborel::capability::range}) != asked.capabilities.end();
}

/// The value of `asked`'s attribute `range`, or none.
std::optional<std::string> range_of(const hello& asked) {
  const auto found = std::ranges::find_if(asked.attributes, [](const auto& each) { return each.first == "range"; });
  return found == asked.attributes.end() ? std::nullopt : std::optional<std::string>{found->second};
}

/// A URI to the servers `hosts`, in the clear, and `more` of its query.
std::string uri_to(const std::string& hosts, const std::string& more = {}) {
  return "turborel://ann@" + hosts + "/?tls_mode=disable&connect_timeout=5" + more;
}

/// 127.0.0.1 at `port`.
std::string loopback(std::uint16_t port) { return "127.0.0.1:" + std::to_string(port); }

} // namespace

/// Verifies: [PROTOCOL Capabilities] Every Hello asks for `range`, whether
/// or not the settings name a range, by settings or by options; a `range`
/// set is Hello's attribute `range`, its decimal value; none, no attribute
/// [CLIENT Where settings come from] [PROTOCOL Hello 'H'].
TEST_CASE("every Hello asks for range, and a range set is its attribute") {
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  {
    const test::sockets::reopening_server plain{0, {}, test::ready({})};
    static_cast<void>(turborel::settings::from_uri(uri_to(loopback(plain.port()))).connect());
    const std::optional<hello> asked = hello_reader{plain.heard()}.read();
    REQUIRE(asked);
    CHECK(asks_range(*asked));
    CHECK_FALSE(range_of(*asked));
  }
  {
    const test::sockets::reopening_server third{0, {}, test::ready({})};
    static_cast<void>(turborel::settings::from_uri(uri_to(loopback(third.port()), "&range=3")).connect());
    const std::optional<hello> asked = hello_reader{third.heard()}.read();
    REQUIRE(asked);
    CHECK(asks_range(*asked));
    CHECK(range_of(*asked) == "3");
  }
  auto [conn, stream] = test::open_scripted(test::ready({}));
  const std::optional<hello> asked = hello_reader{stream->written()}.read();
  REQUIRE(asked);
  CHECK(asks_range(*asked));
}

/// Verifies: [CLIENT Where settings come from] `range` is a whole number
/// from 1, by URI, the program's layer or TURBOREL_RANGE; any other value
/// is an invalid setting (08001), refused before anything is sent.
TEST_CASE("a range not a whole number from 1 is refused") {
  for (const std::string_view bad : {"0", "-1", "x", "1x"}) {
    CAPTURE(bad);
    const std::string uri = uri_to("127.0.0.1:1", "&range=" + std::string{bad});
    CHECK(failure_of([&uri] { static_cast<void>(turborel::settings::from_uri(uri).connect()); }) == "-919 08001");
  }
  turborel::options layer;
  layer.set(turborel::setting::host, "127.0.0.1").set(turborel::setting::user, "ann");
  const auto environment = [](std::string_view value) {
    return [value](std::string_view name) -> std::optional<std::string> {
      return name == "TURBOREL_RANGE" ? std::optional<std::string>{value} : std::nullopt;
    };
  };
  CHECK(turborel::settings::resolve(layer, environment("3")).get(turborel::setting::range) == "3");
  CHECK(failure_of([&layer, &environment] {
          static_cast<void>(turborel::settings::resolve(layer, environment("0")).connect());
        }) == "-919 08001");
  layer.set(turborel::setting::range, "7");
  CHECK(turborel::settings::resolve(layer, environment("3")).get(turborel::setting::range) == "7");
}

/// Verifies: [CLIENT Several servers] A refusal of SQLSTATE 08T03 whose
/// detail names a host and a port, an IPv6 address in brackets, is
/// followed at once with the same settings, as far as three times in a
/// row (Turborel's RULES.md D3610).
TEST_CASE("08T03 is followed to the node that writes the range") {
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  {
    const test::sockets::reopening_server writer{0, {}, test::ready({})};
    const test::sockets::refusing_server other{refusal("08T03", loopback(writer.port()))};
    static_cast<void>(turborel::settings::from_uri(uri_to(loopback(other.port()), "&range=2")).connect());
    const std::optional<hello> asked = hello_reader{writer.heard()}.read();
    REQUIRE(asked);
    CHECK(range_of(*asked) == "2");
  }
  {
    const test::sockets::reopening_server writer{0, {}, test::ready({})};
    const test::sockets::refusing_server third{refusal("08T03", loopback(writer.port()))};
    const test::sockets::refusing_server second{refusal("08T03", loopback(third.port()))};
    const test::sockets::refusing_server first{refusal("08T03", loopback(second.port()))};
    static_cast<void>(turborel::settings::from_uri(uri_to(loopback(first.port()), "&range=2")).connect());
    CHECK(writer.accepted() == 1);
  }
  const test::sockets::reopening_server six{0, {}, test::ready({}), true};
  if (six.port() == 0) {
    SKIP("no ::1 on this platform");
  }
  const test::sockets::refusing_server other{refusal("08T03", "[::1]:" + std::to_string(six.port()))};
  static_cast<void>(turborel::settings::from_uri(uri_to(loopback(other.port()), "&range=2")).connect());
  CHECK(six.accepted() == 1);
}

/// Verifies: [CLIENT Several servers] An 08T03 with no detail, or one of an
/// address with no port or an empty host, is a refusal like any other, as
/// is a fourth in a row, the next host of the settings tried after it
/// (Turborel's RULES.md D3610).
TEST_CASE("08T03 of no address, or a fourth, is not followed") {
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  const test::sockets::reopening_server unseen{0, {}, test::ready({})};
  const std::vector<std::optional<std::string>> no_address{
      std::nullopt,
      "127.0.0.1",
      ":" + std::to_string(unseen.port()),
  };
  for (const std::optional<std::string>& detail : no_address) {
    CAPTURE(detail.value_or("(none)"));
    const test::sockets::refusing_server other{refusal("08T03", detail)};
    const std::string uri = uri_to(loopback(other.port()), "&range=2");
    CHECK(failure_of([&uri] { static_cast<void>(turborel::settings::from_uri(uri).connect()); }) == "-919 08T03");
  }
  CHECK(unseen.accepted() == 0);
  const test::sockets::reopening_server next_host{0, {}, test::ready({})};
  const test::sockets::reopening_server fifth{0, {}, test::ready({})};
  const test::sockets::refusing_server fourth{refusal("08T03", loopback(fifth.port()))};
  const test::sockets::refusing_server third{refusal("08T03", loopback(fourth.port()))};
  const test::sockets::refusing_server second{refusal("08T03", loopback(third.port()))};
  const test::sockets::refusing_server first{refusal("08T03", loopback(second.port()))};
  const std::string hosts = loopback(first.port()) + "," + loopback(next_host.port());
  static_cast<void>(turborel::settings::from_uri(uri_to(hosts, "&range=2")).connect());
  CHECK(fifth.accepted() == 0);
  CHECK(next_host.accepted() == 1);
}

/// Verifies: [CLIENT Several servers] A refusal of SQLSTATE 08T05, a node
/// of several ranges with no default range and a connection naming no
/// range and no database, is passed for the next host as any refusal is,
/// and given as the server told it, its message naming the ranges, where
/// it is the last; 08T04, which no server sends, is a refusal like any
/// other (Turborel's RULES.md D3619).
TEST_CASE("08T05 passes to the next host as any refusal") {
  if (!test::sockets::available()) {
    SKIP("no sockets for a server of the test's own on this platform");
  }
  const std::string_view names = "the node serves ranges 1, 2 and 3 and has no default range";
  {
    const test::sockets::reopening_server several{1000, refusal("08T05", std::nullopt, names), test::ready({})};
    const test::sockets::reopening_server next{0, {}, test::ready({})};
    const std::string hosts = loopback(several.port()) + "," + loopback(next.port());
    static_cast<void>(turborel::settings::from_uri(uri_to(hosts)).connect());
    CHECK(several.accepted() == 1);
    CHECK(next.accepted() == 1);
  }
  for (const std::string_view sqlstate : {"08T05", "08T04"}) {
    CAPTURE(sqlstate);
    const test::sockets::reopening_server alone{1000, refusal(sqlstate, std::nullopt, names), test::ready({})};
    const std::string uri = uri_to(loopback(alone.port()));
    try {
      static_cast<void>(turborel::settings::from_uri(uri).connect());
      FAIL("connected");
    } catch (const turborel::error& e) {
      CHECK(e.sqlcode() == -919);
      CHECK(e.sqlstate() == sqlstate);
      CHECK(e.message() == names);
    }
    CHECK(alone.accepted() == 1);
  }
}

/// Verifies: [PROTOCOL Errors and notices] 25007, a transaction over
/// ranges whose branch on another range would change both definitions and
/// rows, is given with its SQLSTATE, of class 25, invalid transaction
/// state, the connection kept.
TEST_CASE("25007 is given as an invalid transaction state") {
  auto [conn, stream] = test::open_scripted(test::joined({
      test::ready({}),
      test::writer{}
          .u32(static_cast<std::uint32_t>(-917))
          .text("25007")
          .text("schema and data statement mixing not supported")
          .u8(0)
          .u8(0)
          .u8(1)
          .frame('E'),
  }));
  try {
    static_cast<void>(conn.query("CREATE TABLE T (I INTEGER)"));
    FAIL("ran");
  } catch (const turborel::error& e) {
    CHECK(e.sqlcode() == -917);
    CHECK(e.sqlstate() == "25007");
    CHECK(e.sqlstate().substr(0, 2) == "25");
  }
  CHECK_FALSE(conn.lost());
  CHECK(conn.in_transaction());
}

/// Verifies: [CLIENT Where settings come from] A server that is no node of
/// a cluster refuses a `range` with 08004, and with no range set serves
/// the connection, `range` asked and granted [PROTOCOL Capabilities].
TEST_CASE("a server of no cluster refuses a range and grants range") {
  LIVE_OR_SKIP();
  const std::string at = loopback(test::live::port);
  const std::string uri = uri_to(at, "&range=1");
  CHECK(failure_of([&uri] { static_cast<void>(turborel::settings::from_uri(uri).connect()); }).ends_with("08004"));
  const turborel::connection conn = turborel::settings::from_uri(uri_to(at)).connect();
  CHECK(conn.authorization() == "ANN");
  CHECK(conn.granted(turborel::capability::range));
}
