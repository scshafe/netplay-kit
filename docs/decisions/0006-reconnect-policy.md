# 0006: Reconnect policy: a seat is held for the whole match, play never pauses

Status: accepted, 2026-12-07 (the owner, on the November review: "proceed with all
the recommendations"; recorded by the project's agent). The mechanism is a separate
design PR; this record fixes only the policy it must follow.

## Context

Today a connection is bound to one address, a seat is taken once, and
`Match::add_player` refuses once the match runs. A player whose connection drops
(a NAT rebinding, a Wi-Fi roam, a laptop lid) is gone for the rest of the match
after the transport's idle timeout, and their seat plays the game's neutral input
until the end. Over home Wi-Fi and Tailscale this is the main risk to a match
finishing as a real match.

Three questions decide what reconnecting means (review, section 2.5, decision 3):
how long a seat is held, whether the match waits for the absent player, and who
decides what the absent player's character does.

## Decision

- **The seat is held for the rest of the match.** A player who drops may come back
  at any time before the match ends, as often as they need. There is no
  reconnection deadline shorter than the match itself, and no limit on the number
  of returns beyond the rate limits that already apply to joining.
- **Play never pauses.** The match keeps finalising frames on its clock whether or
  not a seat is connected. A returning client is caught up to the present (the
  state transfer that repairs a desync already does this) and plays on from there.
- **The game decides what an absent player does.** While a seat is not connected
  its input comes from the game's `Simulation`, not from a rule in the kit. Today
  that is `neutral_input()`; the design may add a hook so a game can tell absence
  from idleness (for example, to let a bot take over, or to make an absent
  character harmless). Whatever the hook, its result must be decided by the
  server and carried in the canonical inputs, so every client simulates the same
  thing.
- **The result counts.** A match with a seat that was absent for part of it ends
  and reports as usual; the kit does not void it. A game that wants to treat
  absence specially can say so in its own `result_json()`.
- **The kit proves a returning client by the seat's token**, the one the lobby
  issued for the match. It stays valid until the match ends, and only one
  connection holds a seat at a time: the newest valid one wins and the older one is
  closed.

## Alternatives considered

- **Hold the seat for a short window (say 30 s), then free it.** Simpler to bound,
  but a player who comes back after the window finds nothing, and a freed seat in a
  rollback match has no one to give it to.
- **Pause the match until the player returns, or for a while.** Fair in a duel but
  lets one player's network stall everyone, and needs a pause protocol that every
  client agrees on.
- **The kit plays a fixed input for the absent player.** That is what happens now,
  and it is only right when the game's neutral input means "do nothing harmful".

## Consequences

- The seat token becomes a credential that can be presented more than once. On the
  tailnet (decision 0005) that is accepted: the token is only ever sent to its own
  player by the lobby and over the game connection. Before public hosting, the
  encryption work must bind a token to the keys of a connection so that a token
  seen on the wire cannot be used to take a seat.
- The newest connection taking the seat means a stolen token can kick a player.
  On the tailnet that needs someone who can already read the player's traffic.
- The lobby needs no new state: it already tells a seated player their token while
  the room is playing (`POST /api/rooms/<id>/me`). A client that lost its process,
  not only its connection, can come back if it kept its seat secret.
- Rooms stay "playing" while every seat is absent until the match ends by its own
  rules (the game says it is over, or `max_duration`). The design must say whether
  a match with no connected seat for a long time should end as abandoned, and how
  long that is; the default should be generous, since holding the seat is the
  point.
