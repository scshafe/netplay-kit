# 0007: The lobby's write limit: keyed by seat, not by forwarded headers

Status: accepted, 2026-12-07 (the owner, on the November review: "proceed with all
the recommendations"; recorded by the project's agent).

## Context

The lobby limits requests that change something with a token bucket per source
address (2 a second, a burst of 20). Two things make that wrong in the deployed
stack (review defect D1):

- `POST /api/rooms/<id>/me` counts as a write. It changes nothing but the seat's
  "last seen" time, and it is the call a waiting client repeats.
- ledgefall's stack puts `tailscale serve` in front of the lobby, so every player
  arrives from 127.0.0.1 and all of them share one bucket. Two players polling
  `/me` every half second were refused within ten seconds on loopback.

A reverse proxy can say who the client was in `X-Forwarded-For` or `Forwarded`.
Trusting that header is a security choice: if the lobby is ever reachable without
the proxy, anyone can set it and pick their own bucket.

## Decision

- **The lobby does not trust forwarded headers.** The source address it uses is
  the TCP peer's, as now.
- **`/me` with a valid seat secret is not a write.** It is not counted against
  any limit, like `GET /api/rooms/<id>`, which also refreshes the seat.
- **Any other request that presents a valid seat secret is limited per seat**,
  with the same rate and burst as now. Ready and leave are such requests.
- **A request whose secret matches no seat** (or that has none where one is
  needed), `/me` included, is limited per source address, so guessing secrets
  costs the guesser's own bucket.
- **Requests that hold no seat yet** (creating a room, joining one) stay limited
  per source address. Behind a proxy they share one bucket; at 2 a second with a
  burst of 20 that is enough for a group of friends making and filling rooms, and
  it is the only limit on making rooms, so it stays.

## Alternatives considered

- **Trust `X-Forwarded-For` from a loopback peer.** Fixes the proxy case, but a
  lobby that is ever reachable directly (a misconfigured stack, a port published
  by mistake) then lets any client choose its bucket; and `tailscale serve` is not
  the only shape a stack may have.
- **Raise the limit.** Hides the problem until the next game polls a little more.
- **Make `/me` a GET.** It answers with the seat's game token, which should not
  travel in a request a cache or a log may keep as a URL; and it would break the
  current clients. Exempting it keeps the API as it is.

## Consequences

- No client changes: ledgefall's app and bot keep working as written, and stop
  being refused.
- A seated client can call `/me` as often as `GET` on a room. Both are cheap and
  bounded. The rate-limit check moves after the room and seat are looked up; the
  lookup is a constant-time compare over at most 16 seats.
- The HTTP server's cap of 32 open connections per source address also applies to
  the proxy as a whole. It limits long-polls held at once for all players
  together. It is left as is until clients long-poll, and is noted in the design.
- If public hosting is decided (decision 0005), the lobby will sit behind a TLS
  proxy and this question returns: that work must choose how the lobby learns the
  client's address, and record it.
