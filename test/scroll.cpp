/// @file
/// @brief Scrollable cursors *(extension)*: a prepared query's cursor opened
/// scrollable and moved by each orientation, its requests written as the
/// sample frames lay them out, and against a live server [CLIENT Prepared
/// statements] [PROTOCOL Execute 'E'] [PROTOCOL Fetch 'F'].

#include "support/frames.hpp"
#include "support/server.hpp"

#include <turborel/connect.hpp>
#include <turborel/connection.hpp>
#include <turborel/cursor.hpp>
#include <turborel/error.hpp>
#include <turborel/params.hpp>
#include <turborel/result.hpp>
#include <turborel/statement.hpp>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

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

/// Whether the client wrote the sample `name` last, from `at`.
bool wrote(const test::bytes& written, std::size_t at, const std::string& name) {
  const test::bytes& sample = test::frame(name);
  return written.size() == at + sample.size() &&
         std::equal(sample.begin(), sample.end(), written.begin() + static_cast<std::ptrdiff_t>(at));
}

/// The one value of a batch's first row, as an integer.
std::int64_t first_of(const turborel::result& batch) { return batch.at(0).get<std::int64_t>(0); }

} // namespace

/// Verifies: [PROTOCOL Fetch 'F'] Granted `scroll`, a scrollable cursor's
/// Execute carries tail 23 and each move's Fetch tail 24, written as the
/// samples execute-scroll, fetch-prior and fetch-absolute lay them out; a
/// move without `scroll` granted is refused before anything is sent (SQLSTATE
/// 08006) [PROTOCOL Execute 'E'] [PROTOCOL The tail] [PROTOCOL Capabilities]
/// [PROTOCOL Sample frames].
TEST_CASE("a scrollable cursor's requests are the samples'") {
  auto [conn, stream] = test::open_scripted(test::joined({
                                                test::ready({"scroll"}),
                                                test::frame("prepared"),
                                                test::frame("rows"),
                                                test::frame("suspended"),
                                                test::frame("rows"),
                                                test::frame("suspended"),
                                                test::frame("rows"),
                                                test::frame("suspended"),
                                            }),
                                            asking({"scroll"}));
  CHECK(conn.granted(turborel::capability::scroll));
  const turborel::statement prepared = conn.prepare("SELECT K FROM T WHERE K > ?");
  std::size_t at = stream->written().size();
  turborel::cursor scrolled = turborel::cursor::open_scrollable(conn, prepared, turborel::params{}, 10);
  CHECK(wrote(stream->written(), at, "execute-scroll"));
  CHECK(scrolled.scrollable());
  at = stream->written().size();
  CHECK(scrolled.fetch({.how = turborel::orientation::prior, .offset = 0}, 1).size() == 2);
  CHECK(wrote(stream->written(), at, "fetch-prior"));
  at = stream->written().size();
  static_cast<void>(scrolled.fetch({.how = turborel::orientation::absolute, .offset = -2}, 1));
  CHECK(wrote(stream->written(), at, "fetch-absolute"));
  auto [plain, written] = test::open_scripted(test::joined({test::ready({}), test::frame("prepared")}), asking({}));
  const turborel::statement unscrolled = plain.prepare("SELECT K FROM T WHERE K > ?");
  const std::size_t before = written->written().size();
  CHECK(failure_of([&] { static_cast<void>(turborel::cursor::open_scrollable(plain, unscrolled)); }) == "-919 08006");
  CHECK(written->written().size() == before);
  CHECK_FALSE(plain.lost());
}

/// Verifies: [CLIENT Prepared statements] A prepared query's cursor opened
/// scrollable moves Next, Prior, First, Last, Absolute(j) and Relative(j),
/// the row moved to given first, Suspended saying the last move found a
/// row, its own Fetch's rows counted; a move off either end gives none, of
/// SQLSTATE 02000, and leaves the cursor open until it is closed; under
/// autocommit with `fetch-ends`, its transaction ends at its Close alone;
/// a statement not a query opened so runs as any Execute, its tail 23 left
/// aside; a transaction's end, by COMMIT or ROLLBACK, closes every cursor
/// opened in it, scrollable or forward, its Fetch failing with 24000 and
/// its statement's Execute opening it anew with no Close; a move
/// of a cursor not scrollable is refused (SQLSTATE 42000), the cursor left
/// open where it was [PROTOCOL Fetch 'F'] [PROTOCOL Execute 'E'].
TEST_CASE("a scrollable cursor moves by each orientation") {
  LIVE_OR_SKIP();
  turborel::connection conn = test::live::trusted();
  CHECK(conn.granted(turborel::capability::scroll));
  const turborel::statement ten = conn.prepare(
      "WITH RECURSIVE T(N) AS (VALUES CAST(1 AS INTEGER) UNION ALL SELECT N + 1 FROM T WHERE N < 10) SELECT N FROM T");
  turborel::cursor scrolled = turborel::cursor::open_scrollable(conn, ten, turborel::params{}, 2);
  CHECK(scrolled.batch().size() == 2);
  CHECK(first_of(scrolled.fetch(1)) == 3);
  CHECK(first_of(scrolled.fetch({turborel::orientation::prior}, 1)) == 2);
  CHECK(first_of(scrolled.fetch({.how = turborel::orientation::next, .offset = 0}, 1)) == 3);
  CHECK(first_of(scrolled.fetch({.how = turborel::orientation::last, .offset = 0}, 1)) == 10);
  CHECK(first_of(scrolled.fetch({.how = turborel::orientation::prior, .offset = 0}, 1)) == 9);
  CHECK(first_of(scrolled.fetch({.how = turborel::orientation::first, .offset = 0}, 1)) == 1);
  CHECK(first_of(scrolled.fetch({.how = turborel::orientation::absolute, .offset = 4}, 1)) == 4);
  CHECK(first_of(scrolled.fetch({.how = turborel::orientation::absolute, .offset = -2}, 1)) == 9);
  CHECK(first_of(scrolled.fetch({.how = turborel::orientation::relative, .offset = -3}, 1)) == 6);
  const turborel::result& past = scrolled.fetch({.how = turborel::orientation::absolute, .offset = 20}, 1);
  CHECK(past.empty());
  CHECK(past.sqlstate() == "02000");
  CHECK(first_of(scrolled.fetch({.how = turborel::orientation::last, .offset = 0}, 1)) == 10);
  CHECK(scrolled.fetch({.how = turborel::orientation::next, .offset = 0}, 1).empty());
  CHECK(first_of(scrolled.fetch({.how = turborel::orientation::first, .offset = 0}, 3)) == 1);
  CHECK(scrolled.batch().size() == 3);
  CHECK(scrolled.batch().more());
  CHECK(scrolled.fetch({.how = turborel::orientation::last, .offset = 0}, 5).size() == 1);
  CHECK(conn.rows_affected() == 1U);
  CHECK_FALSE(scrolled.fetch({.how = turborel::orientation::absolute, .offset = -20}, 1).more());
  scrolled.close();
  static_cast<void>(conn.query("ROLLBACK"));
  conn.set_autocommit(true);
  turborel::cursor ending = turborel::cursor::open_scrollable(conn, ten, turborel::params{}, 20);
  CHECK(ending.batch().size() == 10);
  CHECK(conn.in_transaction());
  CHECK(first_of(ending.fetch({.how = turborel::orientation::first, .offset = 0}, 1)) == 1);
  ending.close();
  CHECK_FALSE(conn.in_transaction());
  conn.set_autocommit(false);
  static_cast<void>(conn.query("CREATE TABLE SCR (N INTEGER)"));
  static_cast<void>(conn.query("COMMIT"));
  const turborel::statement insert = conn.prepare("INSERT INTO SCR VALUES (1)");
  const turborel::cursor aside = turborel::cursor::open_scrollable(conn, insert);
  CHECK(conn.rows_affected() == 1U);
  CHECK(conn.query("SELECT N FROM SCR").size() == 1);
  turborel::cursor forward = turborel::cursor::open(conn, ten, turborel::params{}, 2);
  CHECK(failure_of([&forward] {
          static_cast<void>(forward.fetch({.how = turborel::orientation::first, .offset = 0}, 1));
        }).ends_with("42000"));
  CHECK(first_of(forward.fetch(1)) == 3);
  CHECK(first_of(forward.fetch({turborel::orientation::next}, 1)) == 4);
  forward.close();
  static_cast<void>(conn.query("ROLLBACK"));
  for (const std::string_view end : {"COMMIT", "ROLLBACK"}) {
    for (const bool scroll : {false, true}) {
      CAPTURE(end, scroll);
      turborel::cursor ended = scroll ? turborel::cursor::open_scrollable(conn, ten, turborel::params{}, 2)
                                      : turborel::cursor::open(conn, ten, turborel::params{}, 2);
      static_cast<void>(conn.query(std::string{end}));
      CHECK(failure_of([&ended] { static_cast<void>(ended.fetch(2)); }).ends_with("24000"));
      CHECK_FALSE(ended.more());
      turborel::cursor anew = scroll ? turborel::cursor::open_scrollable(conn, ten, turborel::params{}, 2)
                                     : turborel::cursor::open(conn, ten, turborel::params{}, 2);
      CHECK(first_of(anew.batch()) == 1);
      anew.close();
      static_cast<void>(conn.query("ROLLBACK"));
    }
  }
}
