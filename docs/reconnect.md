# Reconnect and resume: design

Status: **proposed**, 2026-12-07. Review idea B1 (PR #22), under the policy of decision
0006: a dropped player's seat is held for the rest of the match, play never pauses, and
the game decides what an absent player does. This document is the mechanism. When the
implementation lands, its substance moves into `docs/design.md` ("Session layer") and
this file is removed.

## What happens today

- A seat is taken by a reliable `Join` (room id, the seat's 16-byte token) as the first
  message of a new connection (`GameServer::handle_join`). The token is checked in
  constant time, and only against seats that are not connected.
- `Match::add_player` refuses once the match is running (`src/session/match.cpp`).
- A transport connection is bound to one client address. Packets from another address
  are dropped, and the server forgets the connection after 10 s of silence
  (`ServerConfig::idle_timeout`). The client gives up after 10 s too
  (`ClientConfig::idle_timeout`), and the `ClientSession` ends for good.
- While a seat is not connected, the server finalises its frames with
  `Simulation::neutral_input()`. A connected player whose input is late gets their
  previous input repeated.
- A client too far behind (beyond the 256-frame history) is sent a `Resync`: the
  latest checkpoint's snapshot. A fresh client that is sent `Start` with a start time
  in the past and then a `Resync` already lands at the present. This is how a lagging
  client catches up now.
- When every seat has gone, the match ends at once as `Abandoned`.

So a blip shorter than the 10 s idle timeout already survives, if the address stays
the same. The connection stays up and the history re-sends what was missed. Past 256
frames (about 4 s at 60 Hz), a `Resync` catches the client up. Three things end a
player's match today:

1. **The address changes** (NAT rebinding, a Wi-Fi roam, a switch to a phone's
   hotspot). The old connection goes silent and nothing can replace it.
2. **The outage outlasts the 10 s idle timeout**, or the app is restarted. The seat
   can never be taken again.
3. **Every player drops at once** (the server's own link blips). The match is
   abandoned on the spot.

## Design

### 1. The server lets a token take its seat back

- `GameServer::handle_join`: a token that matches a seat of a running match seats the
  new connection whether or not the seat is connected. If an older connection still
  holds the seat, the server closes it with `DisconnectReason::Replaced`: the newest
  connection wins (decision 0006). The constant-time compare over every seat stays.
- `Match::rejoin(id, seat)`, beside `add_player`, which stays as it is for the waiting
  room. While the match runs:
  - the seat takes the new connection: its `ack`, `pending`, `bad` and
    `resynced` state is reset, and so is `desyncs`, since earlier repairs are not
    held against a new connection;
  - the server sends `Start` again on the new connection, with the original start
    time, then a `Resync` of the latest checkpoint at once. The reliable channel keeps
    them in order;
  - from the next frame the seat's own inputs count again. Frames already finalised
    keep whatever the absent player was given.
- A finished match refuses rejoins. The client sees the connection closed and the
  lobby has the result.
- **Rate limit.** Each rejoin costs a state transfer, up to 64 KiB. At most one rejoin
  per seat per second, with a burst of 3 (a token bucket per seat). Over the limit, the
  `Join` counts as a failed join for that connection, as a wrong token does now.
- **No wire change.** The client already handles `Start` followed by `Resync`.
  An app built against today's kit can come back by making a new `ClientSession`
  with the same `Join`. The first implementation PR proves this with a test. If the
  test finds that a client mishandles a past start time, the fallback is a `Resume`
  message (type 20, `Start`'s layout); clients that predate it would ignore it.

### 2. The game decides what an absent player does

- New optional virtual on `Simulation`:

  ```cpp
  // The input for player `p` while their seat has no connection, given their last
  // canonical input. Default: neutral_input(). Called only on the server; its result
  // is part of the canonical inputs, so every client simulates the same thing.
  virtual void absent_input(PlayerIndex p, std::span<const std::uint8_t> previous,
                            std::span<std::uint8_t> out) const;
  ```

- `Match::finalise` calls it for a seat that is not connected, in place of
  `neutral_input()`. Late input from a connected player is unchanged: their previous
  input is repeated.
- A game that wants players (and its HUD) to know about absence can reserve a bit of
  its input encoding for "absent" and set it here. The kit adds nothing to the frame
  for this. A game is free to make an absent fighter stand still, block, leave the
  stage or hand over to a bot. All of that is deterministic, because only the server
  decides and the result travels as an input.
- The result of `absent_input` does not go through `valid_input`: the game produced
  it, and the network did not.

### 3. A match with nobody connected waits

- `Abandoned` no longer fires the moment `seated()` reaches 0. It fires when no seat
  has been connected for `MatchConfig::abandon_after`, default **120 s**. In the
  meantime frames keep being finalised with absent input: the clock does not stop
  (decision 0006).
- `max_duration` (1 h) still bounds every match.
- `NoShow`, for a match that never started, is unchanged.

### 4. The client comes back by itself

`ClientSession` gains a `Reconnecting` state and a `reconnect` block in its config:

```cpp
struct ReconnectConfig {
  bool enabled = true;                         // only with `join` set (a game server's match)
  transport::Micros silence = 2'000'000;       // nothing heard this long while running: reconnect
  transport::Micros give_up_after = 300'000'000; // then end with Timeout; the app may still start again
};
```

- **When.**
  - While running, nothing has been heard from the server for `silence`. That is
    shorter than the transport's 10 s timeout, and it is what catches a changed
    address, which the old connection can never recover from.
  - Or the transport has failed or timed out.
  - A close for any other reason is final: `Closed` (the match ended), `Replaced` (the
    seat was taken by a newer connection), `ProtocolError` or `ServerShutdown`.
- **How.**
  - The session drops its transport `Client`, makes a new one on the same `Link`
    (a new nonce, so the server treats it as a new connection even from the same
    address), and sends the same `Join`.
  - It keeps its `Simulation` and `Rollback` as they are. When the `Resync` arrives
    they jump to the server's checkpoint, as they do after a desync repair.
  - Attempts back off: 0.5 s, then doubling up to 5 s between handshakes.
- **While reconnecting.** The game keeps rendering its last state. `update()` does not
  advance the simulation, and the `InputSource` is not called.
  `state() == Reconnecting` lets the HUD say so.
- **An app restart.** The app keeps the room id and the seat secret. On start it asks
  the lobby `POST /api/rooms/<id>/me` and, while the room is `playing`, gets the same
  token and server address back. It then makes a new `ClientSession` with that `Join`.
  The kit's lobby client (review idea Q3) will wrap this; until then it is a few lines
  in the app.

### 5. The lobby

No change. A playing room keeps its seats and tokens until the result, and `/me`
already returns the token while the room is `playing`. With decision 0007, a client
polling `/me` while it reconnects is not rate-limited.

## Security

- On the tailnet a seat token now works for the whole match, and a holder can bump
  the current connection (decision 0006 accepts both). The constant-time compare, the
  three-failures limit per connection, the cap on connections that have not joined
  and the rejoin rate limit keep this as costly to abuse as joining is today.
- Before public hosting (decision 0005), the encryption work must bind a token to the
  connection's keys, so that a token seen on the wire cannot take a seat.
- A rejoin cannot make the server send more than one state transfer per second per
  seat. The server never sends anything before a valid `Join` on a connection that has
  completed the handshake, so there is still no amplification.

## Tests

All on `SimNetwork`, except the last.

1. **Roaming**: mid-match, a client's address changes. Within `silence` plus a
   handshake it is playing again, and its checkpoints match the server's from the
   resync on.
2. **App restart**: a client's `ClientSession` is destroyed and a new one is made with
   the same `Join`. This uses only today's client code, which is the compatibility
   claim above.
3. **Newest wins**: two live connections present the same token. The older one is
   closed with `Replaced`, and its session ends without trying to reconnect.
4. **A long outage**: a client is silent for 30 s, longer than the history, then comes
   back. The seat played `absent_input` meanwhile, and the canonical inputs show it.
5. **`absent_input`**: a toy game that marks absence in its input. Server and clients
   agree on every frame.
6. **Nobody connected**: everyone drops for 10 s and comes back, and the match goes
   on. With nobody back for `abandon_after`, it ends `Abandoned`.
7. **Limits**: a rejoin storm is limited, a wrong token still fails, and a finished
   match refuses rejoins.
8. **End to end** (`tests/e2e.sh`): kill a `toy_bot` mid-match and start it again
   with `--rejoin`, which gets its token from `/me`. The match completes and the
   lobby has the result.

## Plan

1. **Server side**: `Match::rejoin`, the rejoin path in `GameServer`, the per-seat
   rate limit, `Simulation::absent_input` and `abandon_after`, with tests 2 to 7.
   This alone lets an app come back by making a new session.
2. **Client side**: `Reconnecting`, silence detection, backoff and `give_up_after`,
   with tests 1 and 3.
3. **Tools and docs**: `toy_bot --rejoin`, the e2e case, `docs/design.md` updated and
   this file removed.

Each step is one PR and keeps `./scripts/verify` green.

## What changes for ledgefall

All of it is additive: a new optional virtual, a new client state, and new config
fields with defaults.

- To benefit, ledgefall would:
  - implement `absent_input` if neutral input is wrong for an absent fighter;
  - show `Reconnecting` in its HUD (its C shim would expose the state);
  - keep the seat secret so it can rejoin after a restart.
- An unmodified ledgefall client still gets one thing: after a restart it can rejoin by
  making a new session, once the server side is deployed.
- I will file a request to ledgefall when step 2 lands, with the exact API.

## Open points for the owner

These are within decision 0006 but are numbers someone has to pick:

- `abandon_after`: 120 s with nobody connected.
- How long the client keeps trying: `give_up_after` 300 s, after which the app may
  still start again from the lobby.
- The rejoin rate: 1 a second, burst 3, per seat.
