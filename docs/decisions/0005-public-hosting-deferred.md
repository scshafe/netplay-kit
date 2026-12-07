# 0005: Public hosting is not the next phase

Status: accepted, 2026-12-07 (the owner, on the November review: "proceed with all
the recommendations"; recorded by the project's agent).

## Context

The kit runs on the owner's tailnet: players reach the lobby and the game server
through a Tailscale node share, which also encrypts their packets. Hosting it for
players without Tailscale needs work the kit has not done: authenticated encryption
of game packets (promised by `docs/brief.md` and `docs/design.md`, "Security"), TLS
in front of the lobby and the control API (decision 0003, "Consequences"), some form
of invitation or sign-in, per-address caps on rooms and connection slots, and a host
reachable from the internet.

The November review (PR #22, `docs/research/REVIEW-AND-ENRICHMENT-2026-11.md` on
its branch, section 2.5, decision 1) asked whether that is the next phase. Its other
candidates, reconnect and a client-facing API, pay off on the tailnet as well.

## Decision

- Public hosting is **not** the next phase. The next work is the defect fixes from
  the review, then reconnect and resume (decision 0006), then the client API.
- The kit keeps assuming a private network for now, as decision 0003 already
  allows: plain HTTP with a shared control secret, unencrypted game packets, no
  accounts.
- The hostile-input rules in `AGENTS.md` do not change. Every parser, limit and
  rate limit is still written as if the peer were on the internet, so that the
  public-hosting work is additive.

## Consequences

- Encryption of game packets (review idea B3) and the public-hosting package (B7)
  wait for a later decision, which will also choose a crypto library (review
  decision 2; decision 0002 requires a record for it).
- A design that would make public hosting harder later (for example, a token that
  can be replayed indefinitely from any address) must say so and say how the
  later work would close it. Decision 0006 is the first case.
- Nothing about the deployed stack changes.
