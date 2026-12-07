/// @file
/// @brief What a connection holds beside turborel-c's handle (RULES.md
/// D10): its notice handler, an exception the handler threw, and the
/// program's stream; and the check each call on it ends with.

#ifndef TURBOREL_SRC_CONNECTION_STATE_HPP
#define TURBOREL_SRC_CONNECTION_STATE_HPP

#include <turborel/connection.hpp>
#include <turborel/turborel.h>

#include "capi.hpp"

#include <cstdint>
#include <exception>
#include <memory>
#include <utility>

namespace turborel {

namespace detail {

/// Ends and frees a connection the program let go of: a transaction open
/// rolled back, then Terminate, whatever SESSION.COMMIT_AT_END says, a
/// ROLLBACK that fails dropping the connection, which the server rolls
/// back; its notice handler, which the connection's state destroys first,
/// cleared before. Nothing is thrown (R-RAII-2).
/// @param conn The connection, never null, as its owner frees none.
inline void close_and_free(trl_conn* conn) noexcept {
  static_cast<void>(trl_conn_set_notice_handler(conn, nullptr, nullptr));
  static_cast<void>(trl_conn_close(conn));
  trl_conn_free(conn);
}

struct prepared;

/// A connection's sessions, as its prepared statements know them: the
/// statements the program let go of, and which session is the
/// connection's now. A Reset or ChangeUser renews the session, taking
/// every statement with it, as does the connection's return to its pool;
/// the connection's end ends them all.
struct session {
  session() = default;
  session(const session&) = delete;
  session(session&&) = delete;
  session& operator=(const session&) = delete;
  session& operator=(session&&) = delete;
  /// Frees the statements let go of, one at a time.
  ~session() { forget(); }

  /// Frees the statements let go of, deallocating none.
  void forget() noexcept;

  /// The statements the program let go of, deallocated before the
  /// connection's next statement request: the last let go of first, each
  /// holding the next.
  std::shared_ptr<prepared> let_go;
  /// The session now, counted from 0 as each is renewed.
  std::uint64_t now{};
};

/// A session's hold on a statement's number, shared by the statement
/// connection::prepare made and those connection::describe made of it.
struct prepared {
  /// The connection's sessions.
  std::weak_ptr<session> of;
  /// The session that prepared it.
  std::uint64_t in{};
  /// Whether connection::deallocate deallocated it.
  bool released{};
  /// The last statement of its number, once the program let go of it.
  owner<trl_statement, trl_statement_free> handle;
  /// The statement let go of before it.
  std::shared_ptr<prepared> next;
};

inline void session::forget() noexcept {
  while (let_go) {
    const std::shared_ptr<prepared> first = std::exchange(let_go, nullptr);
    let_go = std::move(first->next);
  }
}

/// The source files' way to a statement's hold on its number.
struct statement_access {
  /// Ties `made` to the session now of `of`.
  /// @param made The statement.
  /// @param of The connection's sessions.
  static void tie(statement& made, const std::shared_ptr<session>& of) {
    made.server_ = std::make_shared<prepared>(prepared{.of = of, .in = of->now});
  }

  /// Ties `described` to the hold of `prepared_from`, of the same number.
  /// @param described The statement describe made.
  /// @param prepared_from The statement it describes.
  static void share(statement& described, const statement& prepared_from) noexcept {
    described.server_ = prepared_from.server_;
  }

  /// Marks `released` deallocated, so letting go of it sends nothing.
  /// @param released The statement.
  static void deallocated(const statement& released) noexcept {
    if (released.server_) {
      released.server_->released = true;
    }
  }
};

} // namespace detail

/// What a connection holds. It does not move, so turborel-c's callbacks
/// may keep its address as their context.
struct connection::state {
  /// The program's stream, of a connection opened over one; declared
  /// first, so it outlives the connection, which closes it as it is freed.
  std::unique_ptr<byte_stream> stream;
  /// The connection, closed as a transaction open is rolled back before
  /// it is freed (detail::close_and_free).
  detail::owner<trl_conn, detail::close_and_free> conn;
  /// The program's notice handler, if it set one.
  notice_handler handler;
  /// What the handler threw, thrown again once turborel-c's call returns.
  std::exception_ptr pending;
  /// Its sessions, as its prepared statements know them.
  std::shared_ptr<detail::session> session{std::make_shared<detail::session>()};
};

namespace detail {

/// The source files' way to a connection's state.
struct conn_access {
  /// The state of `conn`.
  /// @param conn The connection.
  /// @return Its state.
  [[nodiscard]] static connection::state& of(const connection& conn) noexcept { return *conn.state_; }

  /// Takes turborel-c's connection out of `conn`, which then holds none:
  /// its notice handler, which names the state, cleared first.
  /// @param conn The connection.
  /// @return turborel-c's connection, the caller's.
  [[nodiscard]] static trl_conn* release(connection& conn) noexcept {
    connection::state& held = of(conn);
    static_cast<void>(trl_conn_set_notice_handler(held.conn.get(), nullptr, nullptr));
    held.handler = nullptr;
    session_ended(held);
    return held.conn.release();
  }

  /// Ends the session its statements know: none is deallocated after, as
  /// the session took them, or its pool deallocates them.
  /// @param held The connection's state.
  static void session_ended(connection::state& held) noexcept {
    held.session->forget();
    ++held.session->now;
  }

  /// Deallocates the statements the program let go of, before a
  /// statement's request, their failures not the program's: a connection
  /// lost fails the request after.
  /// @param held The connection's state.
  static void deallocate_let_go(connection::state& held) noexcept {
    std::shared_ptr<detail::prepared>& let_go = held.session->let_go;
    while (let_go) {
      const std::shared_ptr<detail::prepared> first = std::exchange(let_go, nullptr);
      static_cast<void>(trl_deallocate(held.conn.get(), first->handle.get()));
      let_go = std::move(first->next);
    }
  }

  /// Gives a Notice to the handler of a connection's state, as turborel-c
  /// calls it, keeping what the handler throws until the call that read
  /// the Notice returns (R-RAII-2).
  /// @param context The state.
  /// @param notice The Notice.
  static void notice(void* context, const trl_failure* notice) noexcept;

  /// Whether `conn` is over the program's own stream.
  /// @param conn The connection.
  /// @return Whether it is.
  [[nodiscard]] static bool over_stream(const connection& conn) noexcept { return of(conn).stream != nullptr; }

  /// Ends a call on `conn`: throws what a notice handler threw during it,
  /// if one did, else the connection's failure of a status other than OK.
  /// @param conn The connection.
  /// @param status The call's status.
  /// @throws turborel::error As the status says.
  static void check(const connection& conn, trl_status status) {
    connection::state& held = of(conn);
    if (held.pending) {
      const std::exception_ptr thrown = std::exchange(held.pending, nullptr);
      std::rethrow_exception(thrown);
    }
    detail::check(status, trl_conn_failure(held.conn.get()));
  }
};

/// Deallocates the statements the program let go of on `conn`, before it
/// sends a statement's request: a query, a prepare, an execution, a
/// description, a deallocation, a cursor opened or a pipeline run.
/// @param conn The connection.
inline void deallocate_let_go(const connection& conn) noexcept {
  conn_access::deallocate_let_go(conn_access::of(conn));
}

/// Ends a call on `conn`, as conn_access::check does.
/// @param conn The connection.
/// @param status The call's status.
/// @throws turborel::error As the status says.
inline void check_on(const connection& conn, trl_status status) { conn_access::check(conn, status); }

} // namespace detail

} // namespace turborel

#endif // TURBOREL_SRC_CONNECTION_STATE_HPP
