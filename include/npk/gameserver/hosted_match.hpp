#pragma once

// One match hosted by a GameServer (docs/decisions/0008-hosted-matches.md).
// The server handles rooms, tokens, Join, heartbeats and results; the match
// handles everything after a player is seated. The rollback match
// (session::Match around a Simulation) is one implementation; a game with its
// own netcode — a server-authoritative shooter, say — implements this instead
// and passes a MatchFactory to npk::gameserver::run.
//
// A hosted match is hostile-input code: every message comes from the network.
// Bound every length, rate-limit what a connection may cost, and never send
// more than was received before the player proved its seat. The server has
// already checked the seat's token; the match decides what a seated connection
// may do, including whether a late or returning player is let in.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "npk/json/json.hpp"
#include "npk/session/match.hpp"
#include "npk/transport/connection.hpp"
#include "npk/transport/types.hpp"

namespace npk::gameserver {

class HostedMatch {
 public:
  // Why the match ended; the same outcomes session::Match reports.
  enum class End : std::uint8_t { None, Completed, Abandoned, NoShow, TimedOut };

  virtual ~HostedMatch() = default;

  // A connection proved seat `seat` with that seat's token. False to refuse
  // (the server counts it as a failed join). The server never seats two
  // connections in one seat at once (it asks seat_connected first).
  virtual bool add_player(transport::ConnectionId id, std::size_t seat) = 0;
  virtual bool seat_connected(std::size_t seat) const = 0;
  virtual void remove_player(transport::ConnectionId id) = 0;
  virtual void on_message(transport::ConnectionId id, const transport::Message& m) = 0;

  virtual void update(transport::Micros now) = 0;
  // The latest time the server should call update() again (it may call sooner).
  // Default: no preference (the loop's own tick).
  virtual std::optional<transport::Micros> next_wake() const { return std::nullopt; }

  // Over, and the last messages sent: the server reports and lets go.
  virtual bool done() const = 0;

  // For the result the server posts to the lobby.
  virtual End end() const = 0;
  virtual std::uint64_t frames() const = 0;             // steps (or frames) played
  virtual bool seat_joined(std::size_t seat) const = 0;  // ever seated
  virtual std::string result_json() const { return "null"; }
};

// Makes the match for a room of `seats` seats from the room's options, sending
// through `io`. Null: this game cannot run these options (the server answers
// the lobby 400, as today).
using MatchFactory = std::function<std::unique_ptr<HostedMatch>(
    session::MatchIo& io, std::size_t seats, const json::Value& options)>;

}  // namespace npk::gameserver
