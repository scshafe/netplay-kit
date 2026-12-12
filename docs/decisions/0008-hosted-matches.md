# 0008: Hosted matches: the game server can host a match that is not a rollback match

Status: accepted, 2026-12-12 (the owner, in cosmic-frontier's decision 7, "C: split",
and issue #30 on this repository; recorded by the project's agent).

## Context

cosmic-frontier, the online FPS, uses the kit's transport today and wants its
lobby, home page and game server for its milestone 5. Its match is
server-authoritative: the server owns the world, clients send inputs and receive
per-client snapshot updates. Decision 0001 chose rollback for the kit's netcode
and anticipated this: "If a future game is non-deterministic, a snapshot model
would be a new session type beside this one (a new record), not a change to it."

`GameServer` could only host a `session::Match` (the rollback lockstep host)
around a `session::Simulation`. The hosting around the match — rooms, per-seat
tokens, `Join`, heartbeats, the result post, limits — is what cosmic-frontier
needs; the snapshot, prediction and hit-rewind code is not settled and stays in
cosmic-frontier (its decision 7).

## Decision

- **Name the contract the server already uses.** A new interface,
  `npk::gameserver::HostedMatch` (`include/npk/gameserver/hosted_match.hpp`):
  seating (`add_player`, `seat_connected`, `remove_player`), messages
  (`on_message`), the loop (`update`, `done`, `next_wake`), and the result
  (`end`, `frames`, `seat_joined`, `result_json`). It sends through the same
  `session::MatchIo`.
- **Two factories, exactly one set.** `GameServerConfig::factory`
  (a `Simulation`, as today) or `GameServerConfig::match_factory`
  (a `MatchFactory` making a `HostedMatch` from the room's seats and options).
  `create()` refuses both or neither. `npk::gameserver::run` has an overload for
  each. For a `SimulationFactory` the server wraps the existing pair in a
  `RollbackMatch` adapter; the rollback path, its tests and ledgefall do not
  change.
- **The match decides late joins.** The server asks `seat_connected` and
  `add_player` at any time and does not itself refuse a join after the start;
  whether a late or returning player is let in is the match's answer. The
  adapter keeps `session::Match`'s refusal after the start until decision
  0006's mechanism lands; a hosted match may let a dropped player return to its
  seat (cosmic-frontier's policy: play never pauses).
- **Up to 64 seats, by configuration.** `GameServerConfig::max_seats` (default
  `kMaxSeats` = 16, at most `kMaxSeatsLimit` = 64) and `NPK_MAX_SEATS` in both
  executables' environment (the lobby's `LobbyConfig::max_seats` already
  existed; `apps/npk_lobby.cpp` now reads it). The rollback protocol's own
  limits (`session::msg::shape_supported`, 16 players) stay: a rollback game
  with more than 16 seats is still refused; only hosted matches use the higher
  limit. The transport's connection cap is raised to
  `max_matches * max_seats + max_unjoined` (review defect D4, now per config).
- **The loop wakes when the match needs it.** `HostedMatch::next_wake()` (the
  latest time the server should call `update()` again; default: no preference)
  and `GameServer::next_wake()` (the earliest of its matches' wakes and its own
  timers: unjoined deadlines, registration, result retries). The `main` loop
  waits until then, at most the old 2 ms tick and at least 0, instead of always
  2 ms, so a match stepping 60 times a second steps on time. A rollback match
  asks for nothing and its timing does not change.

Rooms, tokens, `Join`, the control API, heartbeats, the result post (the same
`outcome`, `frames`, `joined`, `result` body), the limits and the home page stay
as they are.

## Alternatives considered

- **Keep the game server rollback-only.** cosmic-frontier would fork or
  reimplement the hosting (rooms, tokens, results, registration) to run its own
  match beside it: the duplicated code is the part both games need identical.
- **Put a snapshot session type in the kit now.** Rejected by the owner's split
  (cosmic-frontier decision 7): the shooter's netcode is not settled; the kit
  names the hosting contract and the game brings the match. A snapshot session
  in the kit remains possible later beside this interface (decision 0001).
- **One factory returning a `HostedMatch`, dropping `SimulationFactory`.**
  Breaks every existing caller (ledgefall, the toy server) for no gain; the
  adapter keeps the rollback path byte-for-byte.

## Consequences

- A hosted match is hostile-input code: the server has checked the seat's
  token, but every message after that is the match's to bound, rate-limit and
  validate. The interface header says so; the kit's fuzzing and limits cover
  the hosting, not a game's own match.
- The two `End` enums (`HostedMatch::End`, `session::Match::End`) must keep
  saying the same thing; the adapter casts between them and static_asserts
  hold the values equal.
- The result's `frames` is the match's own count (the adapter reports
  `next_frame()`, as before); `joined` has one entry per seat of the room.
- Decision 0006's reconnect mechanism for rollback is still a separate design
  PR; this record does not change its policy, and the adapter keeps today's
  refusal until it lands.
- `NPK_TICK_RATE` configures the rollback match's tick only; a hosted match
  chooses its own step rate and reports it through `next_wake()`.
