// The game server over a simulated UDP network (for the matches) and real
// loopback TCP (for the control API and the fake lobby), all stepped together.

#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>

#include <atomic>
#include <chrono>
#include <thread>

#include "check.hpp"
#include "npk/gameserver/game_server.hpp"
#include "npk/session/client_session.hpp"
#include "npk/transport/client.hpp"
#include "npk/transport/sim_link.hpp"
#include "toy_game.hpp"

using namespace npk;
using npk::session::Frame;
using npk::transport::Address;
using npk::transport::Micros;

namespace {

constexpr const char* kSecret = "correct-horse-battery-staple";
const Address kServer = Address::v4(10, 0, 0, 1, 7000);

std::string hex_token(int n) {
  std::string t;
  for (int i = 0; i < 16; ++i) {
    char b[3];
    std::snprintf(b, sizeof b, "%02x", (n * 31 + i * 7) & 0xff);
    t += b;
  }
  return t;
}

std::array<std::uint8_t, 16> raw_token(int n) {
  std::array<std::uint8_t, 16> t{};
  for (int i = 0; i < 16; ++i) t[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((n * 31 + i * 7) & 0xff);
  return t;
}

std::string room_body(const std::string& id, std::vector<int> tokens, std::string options = "{}") {
  std::string seats;
  for (int t : tokens) seats += std::string(seats.empty() ? "" : ",") + "{\"token\":\"" + hex_token(t) + "\"}";
  return "{\"room_id\":\"" + id + "\",\"seats\":[" + seats + "],\"options\":" + options + "}";
}

// A lobby that records what the game server sends it.
struct FakeLobby {
  FakeLobby() {
    server = http::Server::listen(Address::loopback_v4(0), [this](const http::Request& r, const Address&, http::Responder rs) {
      if (!http::constant_time_equal(http::bearer_token(r), kSecret)) {
        ++unauthorized;
        rs.send(http::Response::empty(401));
        return;
      }
      if (r.path == "/control/servers") registrations.push_back(r.body);
      else results.emplace_back(r.path, r.body);
      if (fail_results > 0 && r.path != "/control/servers") {
        --fail_results;
        rs.send(http::Response::empty(503));
        return;
      }
      rs.send(http::Response::json(200, "{}"));
    });
    CHECK(server);
  }
  std::unique_ptr<http::Server> server;
  std::vector<std::string> registrations;
  std::vector<std::pair<std::string, std::string>> results;
  int unauthorized = 0, fail_results = 0;
};

struct Fixture {
  struct Player {
    std::unique_ptr<transport::SimLink> link;
    std::unique_ptr<ToyGame> game;
    std::unique_ptr<session::ClientSession> session;
    bool silent = false;
  };

  explicit Fixture(gameserver::GameServerConfig cfg = {}, bool with_lobby = false) : net(5) {
    net.set_default_conditions({.delay = 10'000, .jitter = 3'000});
    link = net.make_link(kServer);
    if (!cfg.factory && !cfg.match_factory) {
      cfg.factory = [](std::size_t n, const json::Value& o) -> std::unique_ptr<session::Simulation> {
        if (n > ToyGame::kMaxPlayers) return nullptr;
        if (const auto* bad = o.find("refuse"); bad && bad->as_bool().value_or(false)) return nullptr;
        auto g = std::make_unique<ToyGame>(n);
        if (const auto* e = o.find("end_after"); e && e->as_int()) g->end_after = static_cast<Frame>(*e->as_int());
        return g;
      };
    }
    cfg.control_secret = cfg.control_secret.empty() ? kSecret : cfg.control_secret;
    cfg.control_bind = Address::loopback_v4(0);
    cfg.transport.seed = 99;
    if (with_lobby) {
      lobby = std::make_unique<FakeLobby>();
      cfg.lobby = "127.0.0.1:" + std::to_string(lobby->server->local_address().port);
      cfg.advertise_control = "gameserver:9000";
      cfg.advertise_udp = "play.example:7000";
      cfg.register_interval = 2'000'000;
      cfg.result_retry = 500'000;
    }
    std::string err;
    gs = gameserver::GameServer::create(*link, std::move(cfg), &err);
    if (!gs) std::fprintf(stderr, "create: %s\n", err.c_str());
    CHECK(gs);
  }

  void step() {
    gs->update(net.now());
    if (lobby) lobby->server->update(net.now());
    caller.update(net.now());
    for (auto& p : players) {
      if (!p.silent) p.session->update(net.now());
    }
    for (auto* c : pumped) c->update(net.now());
    net.advance(1000);
  }
  void run(Micros d) {
    for (Micros t = 0; t < d; t += 1000) step();
  }

  // A call to the control API as the lobby would make it.
  http::Result call(const std::string& method, const std::string& path, const std::string& body,
                    const std::string& secret = kSecret) {
    http::OutgoingRequest q;
    q.method = method;
    q.path = path;
    q.body = body;
    if (!secret.empty()) q.headers.emplace_back("Authorization", "Bearer " + secret);
    std::optional<http::Result> got;
    CHECK(caller.request(gs->control_address(), "gameserver", q, net.now(), [&](const http::Result& r) { got = r; }));
    for (int i = 0; i < 3000 && !got; ++i) step();
    CHECK(got.has_value());
    return *got;
  }
  int status(const http::Result& r) { return r.ok ? r.status : -1; }

  Player& add_player(const std::string& room, int token, std::uint8_t host, Frame end = 0) {
    Player p;
    p.link = net.make_link(Address::v4(10, 1, 0, host, 5000));
    p.game = std::make_unique<ToyGame>(2);
    (void)end;
    session::ClientSessionConfig cc;
    cc.transport.seed = host * 13u;
    cc.join = session::msg::Join{room, raw_token(token)};
    auto script = std::make_shared<std::vector<std::uint8_t>>(toy_inputs(host, 1, 20000));
    p.session = std::make_unique<session::ClientSession>(
        *p.link, kServer, *p.game,
        [script](Frame w, std::span<std::uint8_t> o) {
          o[0] = (*script)[(w % 20000) * 2];
          o[1] = (*script)[(w % 20000) * 2 + 1];
        },
        cc);
    p.session->connect(net.now());
    players.push_back(std::move(p));
    return players.back();
  }

  transport::SimNetwork net;
  std::unique_ptr<transport::SimLink> link;
  std::unique_ptr<FakeLobby> lobby;
  std::unique_ptr<gameserver::GameServer> gs;
  http::Client caller;
  std::vector<Player> players;
  std::vector<transport::Client*> pumped;  // bare clients the test runs along
};

using Players = std::vector<Fixture::Player>;

// ---- a toy hosted match (request 0001 from cosmic-frontier) ----
//
// Not the rollback match: it echoes every message back to its sender, steps at
// 60 Hz from the first seated player, and ends after "end_after" steps, when
// everyone has left, or when nobody came. A dropped player may return to its
// seat while the match runs. Its state is shared with the test so the seating
// and the echoes can be checked from outside.

struct EchoState {
  std::size_t seats = 0;
  std::vector<std::optional<transport::ConnectionId>> seated;
  std::vector<bool> joined;
  std::uint64_t steps = 0, echoes = 0, end_after = 0;
  bool started = false, finished = false;
  gameserver::HostedMatch::End end = gameserver::HostedMatch::End::None;
  Micros next_step = 0, first_update = -1;
};

class EchoMatch final : public gameserver::HostedMatch {
 public:
  EchoMatch(session::MatchIo& io, std::size_t seats, const json::Value& options, std::shared_ptr<EchoState> st)
      : io_(io), st_(std::move(st)) {
    st_->seats = seats;
    st_->seated.resize(seats);
    st_->joined.resize(seats, false);
    if (const auto* e = options.find("end_after"); e && e->as_int() && *e->as_int() > 0)
      st_->end_after = static_cast<std::uint64_t>(*e->as_int());
  }

  bool add_player(transport::ConnectionId id, std::size_t seat) override {
    if (seat >= st_->seats || st_->seated[seat]) return false;
    st_->seated[seat] = id;
    st_->joined[seat] = true;
    return true;
  }
  bool seat_connected(std::size_t seat) const override { return seat < st_->seats && st_->seated[seat].has_value(); }
  void remove_player(transport::ConnectionId id) override {
    for (auto& s : st_->seated) {
      if (s == id) s.reset();
    }
  }
  void on_message(transport::ConnectionId id, const transport::Message& m) override {
    if (!seat_of(id)) return;  // only a seated connection
    ++st_->echoes;
    if (m.channel == transport::Channel::Reliable) io_.send_reliable(id, m.data);
    else io_.send_unreliable(id, m.data);
  }
  void update(Micros now) override {
    if (st_->finished) return;
    if (st_->first_update < 0) st_->first_update = now;
    const bool any = std::any_of(st_->seated.begin(), st_->seated.end(),
                                 [](const auto& s) { return s.has_value(); });
    if (!st_->started) {
      if (any) {
        st_->started = true;
        st_->next_step = now + 16'667;
      } else if (now - st_->first_update >= 5'000'000) {
        finish(End::NoShow);
      }
      return;
    }
    if (!any) {
      finish(End::Abandoned);
      return;
    }
    while (!st_->finished && now >= st_->next_step) {
      ++st_->steps;
      st_->next_step += 16'667;
      if (st_->end_after != 0 && st_->steps >= st_->end_after) finish(End::Completed);
    }
  }
  std::optional<Micros> next_wake() const override {
    if (st_->finished || !st_->started) return std::nullopt;
    return st_->next_step;
  }
  bool done() const override { return st_->finished; }
  End end() const override { return st_->end; }
  std::uint64_t frames() const override { return st_->steps; }
  bool seat_joined(std::size_t seat) const override { return seat < st_->seats && st_->joined[seat]; }
  std::string result_json() const override {
    return "{\"echoes\":" + std::to_string(st_->echoes) + ",\"steps\":" + std::to_string(st_->steps) + "}";
  }

 private:
  void finish(End why) {
    st_->finished = true;
    st_->end = why;
  }
  std::optional<std::size_t> seat_of(transport::ConnectionId id) const {
    for (std::size_t i = 0; i < st_->seated.size(); ++i) {
      if (st_->seated[i] == id) return i;
    }
    return std::nullopt;
  }
  session::MatchIo& io_;
  std::shared_ptr<EchoState> st_;
};

// One registry per fixture: the factory records each room's state in order.
struct EchoRegistry {
  std::vector<std::shared_ptr<EchoState>> rooms;
};

gameserver::MatchFactory echo_factory(std::shared_ptr<EchoRegistry> reg) {
  return [reg](session::MatchIo& io, std::size_t seats, const json::Value& options) -> std::unique_ptr<gameserver::HostedMatch> {
    if (const auto* bad = options.find("refuse"); bad && bad->as_bool().value_or(false)) return nullptr;
    auto st = std::make_shared<EchoState>();
    reg->rooms.push_back(st);
    return std::make_unique<EchoMatch>(io, seats, options, st);
  };
}

void creating_a_game_and_playing_it() {
  Fixture f;
  auto r = f.call("POST", "/rooms", room_body("alpha", {1, 2}));
  CHECK(f.status(r) == 201);
  CHECK(f.gs->match_count() == 1);
  f.add_player("alpha", 1, 1);
  f.add_player("alpha", 2, 2);
  f.run(6'000'000);
  for (auto& p : f.players) CHECK(p.session->state() == session::ClientSession::State::Running);
  CHECK(f.gs->stats().joins_ok == 2);
  // Both are in the same match: seats 0 and 1, and the same canonical history.
  CHECK(f.players[0].session->player() != f.players[1].session->player());
  CHECK(!f.players[0].session->checkpoints().empty());
  const auto a = f.players[0].session->checkpoints(), b = f.players[1].session->checkpoints();
  for (const auto& x : a) {
    for (const auto& y : b) {
      if (x.frame == y.frame) CHECK(x.hash == y.hash);
    }
  }
  auto s = json::parse(f.call("GET", "/status", "").body);
  CHECK(s && *s->find("matches")->as_int() == 1 && s->find("rooms")->as_array()->size() == 1);
}

void the_room_view_shows_options_and_no_tokens() {
  Fixture f;
  CHECK(f.status(f.call("POST", "/rooms", room_body("opt", {1, 2}, "{\"stage\":\"Quarry\",\"stocks\":3}"))) == 201);
  auto v = f.call("GET", "/rooms/opt", "");
  auto doc = json::parse(v.body);
  CHECK(f.status(v) == 200 && doc && *doc->find("seats")->as_int() == 2);
  CHECK(json::dump(*doc->find("options")) == json::dump(*json::parse("{\"stage\":\"Quarry\",\"stocks\":3}")));
  CHECK(v.body.find("token") == std::string::npos);
  CHECK(f.status(f.call("GET", "/rooms/none", "")) == 404);
  CHECK(f.status(f.call("POST", "/rooms", room_body("str", {3, 4}, "\"3 stocks\""))) == 201);
  CHECK(*json::parse(f.call("GET", "/rooms/str", "").body)->find("options")->as_string() == "3 stocks");
}

void many_matches_at_once_and_capacity() {
  gameserver::GameServerConfig cfg;
  cfg.max_matches = 2;
  Fixture f(std::move(cfg));
  CHECK(f.status(f.call("POST", "/rooms", room_body("a", {1, 2}))) == 201);
  CHECK(f.status(f.call("POST", "/rooms", room_body("b", {3, 4}))) == 201);
  auto full = f.call("POST", "/rooms", room_body("c", {5, 6}));
  CHECK(f.status(full) == 409 && json::parse(full.body)->find("error")->as_string()->compare("full") == 0);
  auto dup = f.call("POST", "/rooms", room_body("a", {7, 8}));
  CHECK(f.status(dup) == 409);  // full is checked after exists
  // Two matches play at the same time, each with its own pair.
  f.add_player("a", 1, 1);
  f.add_player("a", 2, 2);
  f.add_player("b", 3, 3);
  f.add_player("b", 4, 4);
  f.run(5'000'000);
  for (auto& p : f.players) CHECK(p.session->state() == session::ClientSession::State::Running);
  CHECK(f.players[0].session->checkpoints().size() >= 3 && f.players[2].session->checkpoints().size() >= 3);
  // Cancelling frees a place and ends that match's connections.
  CHECK(f.status(f.call("DELETE", "/rooms/a", "")) == 204);
  CHECK(f.status(f.call("DELETE", "/rooms/a", "")) == 404);
  f.run(1'000'000);
  CHECK(f.gs->match_count() == 1);
  CHECK(f.players[0].session->state() == session::ClientSession::State::Ended);
  CHECK(f.players[2].session->state() == session::ClientSession::State::Running);
  CHECK(f.status(f.call("POST", "/rooms", room_body("c", {5, 6}))) == 201);
}

// Review defect D4: the transport's connection cap was its own default (64), whatever max_matches was, so the
// players of matches the server had accepted could be refused, silently. The cap now covers every seat.
void every_seat_of_every_match_can_connect() {
  gameserver::GameServerConfig cfg;
  cfg.max_matches = 5;
  cfg.transport.max_connections = 4;  // too small, as 64 is for 16 four-seat matches
  Fixture f(std::move(cfg));
  for (int m = 0; m < 5; ++m) {
    CHECK(f.status(f.call("POST", "/rooms", room_body("m" + std::to_string(m), {2 * m + 1, 2 * m + 2}))) == 201);
  }
  for (int m = 0; m < 5; ++m) {
    f.add_player("m" + std::to_string(m), 2 * m + 1, static_cast<std::uint8_t>(2 * m + 1));
    f.add_player("m" + std::to_string(m), 2 * m + 2, static_cast<std::uint8_t>(2 * m + 2));
  }
  f.run(3'000'000);
  for (auto& p : f.players) CHECK(p.session->state() == session::ClientSession::State::Running);
  CHECK(f.gs->transport().connection_count() == 10);
}

void the_control_api_needs_the_secret_and_checks_its_input() {
  Fixture f;
  CHECK(f.status(f.call("POST", "/rooms", room_body("x", {1}), "")) == 401);
  CHECK(f.status(f.call("POST", "/rooms", room_body("x", {1}), "wrong-secret-of-some-length")) == 401);
  CHECK(f.status(f.call("POST", "/rooms", room_body("x", {1}), std::string(kSecret).substr(0, 20))) == 401);
  CHECK(f.status(f.call("POST", "/rooms", room_body("x", {1}), std::string(kSecret) + "x")) == 401);
  CHECK(f.status(f.call("GET", "/status", "", "")) == 401);
  CHECK(f.gs->stats().unauthorized == 5 && f.gs->match_count() == 0);

  const std::string good = room_body("x", {1, 2});
  for (const std::string& bad : {
           std::string("[]"), std::string("{"), std::string("{}"),
           room_body("bad id", {1}), room_body("", {1}), room_body(std::string(33, 'a'), {1}),
           std::string("{\"room_id\":\"x\",\"seats\":[]}"), std::string("{\"room_id\":\"x\",\"seats\":{}}"),
           room_body("x", {1, 1}),  // the same token twice
           std::string("{\"room_id\":\"x\",\"seats\":[{\"token\":\"abc\"}]}"),
           std::string("{\"room_id\":\"x\",\"seats\":[{\"token\":\"") + std::string(32, 'g') + "\"}]}",
           std::string("{\"room_id\":\"x\",\"seats\":[{}]}"),
           room_body("x", {1, 2}, "[]"),         // options must be an object
           room_body("x", {1, 2}, "{\"refuse\":true}"),  // the game declines
           room_body("x", {1, 2, 3, 4, 5}),      // more seats than the game supports
       }) {
    CHECK(f.status(f.call("POST", "/rooms", bad)) == 400);
  }
  CHECK(f.gs->match_count() == 0);
  CHECK(f.status(f.call("GET", "/rooms", "")) == 405);
  CHECK(f.status(f.call("GET", "/elsewhere", "")) == 404);
  CHECK(f.status(f.call("PUT", "/rooms", good)) == 405);
  CHECK(f.status(f.call("POST", "/status", "")) == 405);
  CHECK(f.status(f.call("POST", "/rooms", good)) == 201);
}

void a_short_secret_or_no_factory_is_refused() {
  transport::SimNetwork net(1);
  auto link = net.make_link(kServer);
  gameserver::GameServerConfig cfg;
  cfg.control_bind = Address::loopback_v4(0);
  std::string err;
  CHECK(!gameserver::GameServer::create(*link, cfg, &err) && !err.empty());  // no factory
  cfg.factory = [](std::size_t, const json::Value&) { return std::unique_ptr<session::Simulation>(); };
  CHECK(!gameserver::GameServer::create(*link, cfg, &err));  // no secret
  cfg.control_secret = "short";
  CHECK(!gameserver::GameServer::create(*link, cfg, &err));
  cfg.control_secret = kSecret;
  cfg.max_matches = gameserver::kMaxMatches + 1;
  CHECK(!gameserver::GameServer::create(*link, cfg, &err));
  cfg.max_matches = 16;
  CHECK(gameserver::GameServer::create(*link, cfg, &err));
}

// A bare transport client that tries to join with the given room and token.
struct Joiner {
  Joiner(Fixture& f, std::uint8_t host) {
    link = f.net.make_link(Address::v4(10, 2, 0, host, 5000));
    client = std::make_unique<transport::Client>(*link, kServer, transport::ClientConfig{.seed = host * 7u});
    client->connect(f.net.now());
    f.pumped.push_back(client.get());
  }
  void join(const std::string& room, int token) {
    std::vector<std::uint8_t> m;
    session::msg::encode_join({room, raw_token(token)}, m);
    client->send_reliable(m);
  }
  std::unique_ptr<transport::SimLink> link;
  std::unique_ptr<transport::Client> client;
};

void only_the_right_token_gets_a_seat() {
  Fixture f;
  CHECK(f.status(f.call("POST", "/rooms", room_body("r1", {1, 2}))) == 201);
  CHECK(f.status(f.call("POST", "/rooms", room_body("r2", {3, 4}))) == 201);
  struct Try { const char* room; int token; bool ok; };
  const Try tries[] = {{"r1", 99, false}, {"nope", 1, false}, {"r2", 1, false}, {"r1", 1, true}, {"r1", 1, false},  // already taken
                       {"r1", 2, true}, {"r2", 4, true}};
  std::uint8_t host = 1;
  std::vector<std::unique_ptr<Joiner>> js;
  for (const Try& t : tries) {
    auto j = std::make_unique<Joiner>(f, host++);
    f.run(300'000);  // connected
    j->join(t.room, t.token);
    f.run(300'000);
    CHECK((j->client->state() == transport::Client::State::Connected) == true);  // a first failure does not close
    js.push_back(std::move(j));
  }
  CHECK(f.gs->stats().joins_ok == 3 && f.gs->stats().joins_failed == 4);
}

void bad_joiners_are_closed() {
  gameserver::GameServerConfig cfg;
  cfg.unjoined_timeout = 2'000'000;
  Fixture f(std::move(cfg));
  CHECK(f.status(f.call("POST", "/rooms", room_body("r", {1, 2}))) == 201);
  // Three wrong tries and the connection is closed.
  Joiner a(f, 1);
  f.run(300'000);
  for (int i = 0; i < 3; ++i) {
    a.join("r", 50 + i);
    f.run(300'000);
  }
  CHECK(a.client->state() == transport::Client::State::Closed);
  // Garbage instead of a Join counts as a failure too, on either channel.
  Joiner b(f, 2);
  f.run(300'000);
  b.client->send_unreliable(std::vector<std::uint8_t>{1, 2, 3});
  b.client->send_reliable(std::vector<std::uint8_t>{});
  b.client->send_reliable(std::vector<std::uint8_t>(40, 0xff));
  f.run(500'000);
  CHECK(b.client->state() == transport::Client::State::Closed);
  // One that says nothing is dropped at the unjoined timeout.
  Joiner c(f, 3);
  f.run(1'000'000);
  CHECK(c.client->state() == transport::Client::State::Connected);
  f.run(2'000'000);
  CHECK(c.client->state() == transport::Client::State::Closed);
  CHECK(f.gs->stats().unjoined_timeouts >= 1);
  // A player who joined cannot be locked out by those: the right token still works.
  Joiner d(f, 4);
  f.run(300'000);
  d.join("r", 1);
  f.run(300'000);
  CHECK(f.gs->stats().joins_ok == 1);
}

void a_finished_match_reports_its_result() {
  Fixture f({}, true);
  CHECK(f.status(f.call("POST", "/rooms", room_body("g1", {1, 2}, "{\"end_after\":240}"))) == 201);
  f.add_player("g1", 1, 1);
  f.add_player("g1", 2, 2);
  f.run(8'000'000);
  CHECK(f.gs->match_count() == 0);
  CHECK(f.gs->stats().results_sent == 1);
  CHECK(f.lobby->results.size() == 1 && f.lobby->results[0].first == "/control/rooms/g1/result");
  auto v = json::parse(f.lobby->results[0].second);
  CHECK(v && *v->find("room_id")->as_string() == "g1" && *v->find("outcome")->as_string() == "completed");
  CHECK(*v->find("frames")->as_int() == 240);
  CHECK(v->find("joined")->as_array()->size() == 2 && *v->find("joined")->as_array()->at(0).as_bool());
  CHECK(v->find("result")->find("hp")->as_array()->size() == 2 && *v->find("result")->find("steps")->as_int() == 240);
  // The clients saw the end of the connection.
  for (auto& p : f.players) CHECK(p.session->state() == session::ClientSession::State::Ended);
  // The slot is free again.
  CHECK(f.status(f.call("POST", "/rooms", room_body("g2", {3, 4}))) == 201);
}

// Review defect D3: the server ignored every message once the game was over, so the clients' acknowledgements
// of the last frames never counted and every match lingered for the whole flush timeout (3 s) before it ended,
// reported its result and let its clients go.
void a_finished_match_lets_go_once_the_clients_have_the_end() {
  Fixture f({}, true);
  CHECK(f.status(f.call("POST", "/rooms", room_body("e1", {1, 2}, "{\"end_after\":120}"))) == 201);
  f.add_player("e1", 1, 1);
  f.add_player("e1", 2, 2);
  const Micros t0 = f.net.now();
  while (f.gs->match_count() > 0 && f.net.now() - t0 < 10'000'000) f.step();
  const Micros took = f.net.now() - t0;
  // 0.5 s start delay + 2 s of play (120 frames) + a few round trips of about 25 ms; the flush timeout is 3 s.
  CHECK(f.gs->match_count() == 0);
  CHECK(took < 3'000'000);
  f.run(1'000'000);
  CHECK(f.gs->stats().results_sent == 1);
  for (auto& p : f.players) CHECK(p.session->state() == session::ClientSession::State::Ended);
}

void registration_is_repeated_and_authenticated() {
  Fixture f({}, true);
  f.run(7'000'000);
  CHECK(f.lobby->registrations.size() >= 3);
  auto v = json::parse(f.lobby->registrations[0]);
  CHECK(v && *v->find("control")->as_string() == "gameserver:9000" && *v->find("udp")->as_string() == "play.example:7000");
  CHECK(*v->find("max_matches")->as_int() == 16 && *v->find("matches")->as_int() == 0);
  CHECK(f.lobby->unauthorized == 0 && f.gs->stats().registrations_ok >= 3);
  // A boot id that stays the same for the process, and the rooms it holds (none yet).
  const std::string boot = *v->find("boot")->as_string();
  CHECK(boot.size() == 16);
  CHECK(v->find("rooms")->is_array() && v->find("rooms")->as_array()->empty());
  auto last = json::parse(f.lobby->registrations.back());
  CHECK(last && *last->find("boot")->as_string() == boot);
}

// The registration lists running rooms and rooms whose result is still being retried, so the lobby does not
// fail a room before its result arrives; a room is unlisted once its result is delivered or given up on.
void registration_lists_the_rooms_held() {
  gameserver::GameServerConfig cfg;
  cfg.max_result_tries = 20;  // the fixture retries every 0.5 s and registers every 2 s
  Fixture f(std::move(cfg), true);
  f.lobby->fail_results = 1000;
  CHECK(f.status(f.call("POST", "/rooms", room_body("h1", {1, 2}, "{\"end_after\":120}"))) == 201);
  f.add_player("h1", 1, 1);
  f.add_player("h1", 2, 2);
  auto listed = [&](const std::string& id) {
    auto v = json::parse(f.lobby->registrations.back());
    CHECK(v);
    for (const auto& r : *v->find("rooms")->as_array()) {
      if (*r.as_string() == id) return true;
    }
    return false;
  };
  f.run(2'500'000);
  CHECK(f.gs->match_count() == 1 && listed("h1"));
  for (int i = 0; i < 20'000 && f.gs->match_count() > 0; ++i) f.run(1000);
  CHECK(f.gs->match_count() == 0);
  f.run(2'500'000);  // the match ended; its result is still being retried
  CHECK(f.gs->stats().results_dropped == 0 && !f.lobby->results.empty());
  CHECK(listed("h1"));
  f.run(15'000'000);  // given up on
  CHECK(f.gs->stats().results_dropped == 1);
  CHECK(!listed("h1"));
}

// Review defect D5: the game server looked the lobby's name up with a blocking call from update(), so a slow
// resolver stopped every match on the server. Here the first lookup finds nothing (the lobby's name is not in
// DNS yet, as when containers start together) and the next ones take a second each.
void a_slow_resolver_does_not_stop_the_matches() {
  auto lobby = std::make_unique<FakeLobby>();
  const std::uint16_t port = lobby->server->local_address().port;
  auto calls = std::make_shared<std::atomic<int>>(0);
  gameserver::GameServerConfig cfg;
  cfg.lobby = "lobby.test:" + std::to_string(port);
  cfg.advertise_control = "gameserver:9000";
  cfg.advertise_udp = "play.example:7000";
  cfg.register_interval = 2'000'000;
  cfg.resolve = [calls, port](const std::string& host, std::uint16_t p) -> std::optional<Address> {
    if (host != "lobby.test" || p != port) return std::nullopt;
    if (calls->fetch_add(1) == 0) return std::nullopt;
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    return Address::loopback_v4(port);
  };
  using Clock = std::chrono::steady_clock;
  auto worst = Clock::duration::zero();
  auto t = Clock::now();
  Fixture f(std::move(cfg));
  worst = std::max(worst, Clock::now() - t);
  f.lobby = std::move(lobby);
  CHECK(f.status(f.call("POST", "/rooms", room_body("s1", {1, 2}))) == 201);
  f.add_player("s1", 1, 1);
  f.add_player("s1", 2, 2);
  const auto start = Clock::now();
  while (f.lobby->registrations.empty() && Clock::now() - start < std::chrono::seconds(20)) {
    t = Clock::now();
    f.step();
    worst = std::max(worst, Clock::now() - t);
  }
  CHECK(calls->load() >= 2);                  // it did go back to the resolver
  CHECK(!f.lobby->registrations.empty());     // and registered once the answer came
  CHECK(worst < std::chrono::milliseconds(300));  // while no update waited for it
  for (auto& p : f.players) CHECK(p.session->state() == session::ClientSession::State::Running);
}

void results_are_retried_and_then_dropped() {
  gameserver::GameServerConfig cfg;
  cfg.max_result_tries = 3;
  Fixture f(std::move(cfg), true);
  f.lobby->fail_results = 2;  // answers 503 twice, then 200
  CHECK(f.status(f.call("POST", "/rooms", room_body("t1", {1, 2}, "{\"end_after\":120}"))) == 201);
  f.add_player("t1", 1, 1);
  f.add_player("t1", 2, 2);
  f.run(9'000'000);
  CHECK(f.lobby->results.size() == 3 && f.gs->stats().results_sent == 1 && f.gs->stats().results_dropped == 0);

  f.lobby->fail_results = 100;  // never
  CHECK(f.status(f.call("POST", "/rooms", room_body("t2", {3, 4}, "{\"end_after\":120}"))) == 201);
  f.add_player("t2", 3, 3);
  f.add_player("t2", 4, 4);
  f.run(12'000'000);
  CHECK(f.gs->stats().results_dropped == 1);
}

void nobody_showing_up_and_everybody_leaving() {
  gameserver::GameServerConfig cfg;
  cfg.match.join_timeout = 3'000'000;
  Fixture f(std::move(cfg), true);
  CHECK(f.status(f.call("POST", "/rooms", room_body("n1", {1, 2}))) == 201);
  f.add_player("n1", 1, 1);  // the second never comes
  f.run(5'000'000);
  CHECK(f.gs->match_count() == 0);
  CHECK(f.lobby->results.size() == 1);
  auto v = json::parse(f.lobby->results[0].second);
  CHECK(*v->find("outcome")->as_string() == "no_show");
  CHECK(!*v->find("joined")->as_array()->at(1).as_bool() && *v->find("joined")->as_array()->at(0).as_bool());

  CHECK(f.status(f.call("POST", "/rooms", room_body("n2", {3, 4}))) == 201);
  f.add_player("n2", 3, 3);
  f.add_player("n2", 4, 4);
  f.run(3'000'000);
  f.players[1].session->disconnect();  // n1's lone player is players[0]
  f.players[2].session->disconnect();
  f.run(2'000'000);
  CHECK(f.gs->match_count() == 0);
  CHECK(f.lobby->results.size() == 2);
  CHECK(*json::parse(f.lobby->results[1].second)->find("outcome")->as_string() == "abandoned");
}

// ---- hosted matches (request 0001 from cosmic-frontier) ----

void exactly_one_factory_is_required() {
  transport::SimNetwork net(1);
  auto link = net.make_link(kServer);
  gameserver::GameServerConfig cfg;
  cfg.control_bind = Address::loopback_v4(0);
  cfg.control_secret = kSecret;
  std::string err;
  CHECK(!gameserver::GameServer::create(*link, cfg, &err) && !err.empty());  // neither
  cfg.factory = [](std::size_t, const json::Value&) { return std::unique_ptr<session::Simulation>(); };
  cfg.match_factory = echo_factory(std::make_shared<EchoRegistry>());
  CHECK(!gameserver::GameServer::create(*link, cfg, &err) && !err.empty());  // both
  cfg.factory = nullptr;
  CHECK(gameserver::GameServer::create(*link, cfg, &err));  // a match factory alone
  cfg.max_seats = 0;
  CHECK(!gameserver::GameServer::create(*link, cfg, &err));
  cfg.max_seats = gameserver::kMaxSeatsLimit + 1;
  CHECK(!gameserver::GameServer::create(*link, cfg, &err));
  cfg.max_seats = gameserver::kMaxSeatsLimit;
  CHECK(gameserver::GameServer::create(*link, cfg, &err));
}

void a_hosted_match_is_seated_by_token_and_reports_its_result() {
  auto reg = std::make_shared<EchoRegistry>();
  gameserver::GameServerConfig cfg;
  cfg.match_factory = echo_factory(reg);
  Fixture f(std::move(cfg), true);
  CHECK(f.status(f.call("POST", "/rooms", room_body("h", {1, 2}, "{\"end_after\":240}"))) == 201);
  CHECK(f.status(f.call("POST", "/rooms", room_body("h", {3, 4}))) == 409);  // exists, as today
  CHECK(f.status(f.call("POST", "/rooms", room_body("no", {1, 2}, "{\"refuse\":true}"))) == 400);  // the match declines
  // A wrong token and a room that does not exist fail as today.
  Joiner bad(f, 1);
  Joiner noroom(f, 2);
  f.run(300'000);
  bad.join("h", 99);
  noroom.join("nope", 1);
  f.run(300'000);
  CHECK(f.gs->stats().joins_failed == 2);
  Joiner a(f, 3);
  f.run(300'000);
  a.join("h", 1);
  f.run(300'000);
  auto st = reg->rooms[0];
  CHECK(f.gs->stats().joins_ok == 1 && st->seated[0].has_value() && !st->seated[1].has_value());
  // A seat already taken is refused while its connection holds it.
  Joiner dup(f, 4);
  f.run(300'000);
  dup.join("h", 1);
  f.run(300'000);
  CHECK(f.gs->stats().joins_failed == 3);
  Joiner b(f, 5);
  f.run(300'000);
  b.join("h", 2);
  f.run(300'000);
  CHECK(st->seated[1].has_value() && f.gs->stats().joins_ok == 2);
  // A message from a seated connection goes to the match, and its answer comes back.
  const std::vector<std::uint8_t> payload{9, 8, 7};
  a.client->send_reliable(payload);
  f.run(300'000);
  bool echoed = false;
  while (auto m = a.client->poll_message()) {
    if (std::vector<std::uint8_t>(m->data.begin(), m->data.end()) == payload) echoed = true;
  }
  CHECK(echoed && st->echoes >= 1);
  // The match ends; the result carries its own outcome, frames, joined and account.
  for (int i = 0; i < 20'000 && f.gs->match_count() > 0; ++i) f.run(1000);
  CHECK(f.gs->match_count() == 0);
  f.run(1'000'000);  // the result's round trip to the lobby
  CHECK(f.gs->stats().results_sent == 1);
  CHECK(f.lobby->results.size() == 1 && f.lobby->results[0].first == "/control/rooms/h/result");
  auto v = json::parse(f.lobby->results[0].second);
  CHECK(v && *v->find("outcome")->as_string() == "completed");
  CHECK(*v->find("frames")->as_int() == 240);
  CHECK(v->find("joined")->as_array()->size() == 2 && *v->find("joined")->as_array()->at(0).as_bool() &&
        *v->find("joined")->as_array()->at(1).as_bool());
  CHECK(*v->find("result")->find("steps")->as_int() == 240 && *v->find("result")->find("echoes")->as_int() >= 1);
  // The connections were let go.
  CHECK(a.client->state() == transport::Client::State::Closed);
  CHECK(b.client->state() == transport::Client::State::Closed);
}

void a_hosted_match_with_no_players_reports_no_show() {
  auto reg = std::make_shared<EchoRegistry>();
  gameserver::GameServerConfig cfg;
  cfg.match_factory = echo_factory(reg);
  Fixture f(std::move(cfg), true);
  CHECK(f.status(f.call("POST", "/rooms", room_body("ns", {1, 2}))) == 201);
  f.run(6'000'000);
  CHECK(f.gs->match_count() == 0);
  CHECK(f.lobby->results.size() == 1);
  auto v = json::parse(f.lobby->results[0].second);
  CHECK(v && *v->find("outcome")->as_string() == "no_show");
  CHECK(*v->find("frames")->as_int() == 0);
  CHECK(v->find("joined")->as_array()->size() == 2 && !*v->find("joined")->as_array()->at(0).as_bool() &&
        !*v->find("joined")->as_array()->at(1).as_bool());
}

void a_hosted_match_lets_a_dropped_player_return() {
  auto reg = std::make_shared<EchoRegistry>();
  gameserver::GameServerConfig cfg;
  cfg.match_factory = echo_factory(reg);
  Fixture f(std::move(cfg));
  CHECK(f.status(f.call("POST", "/rooms", room_body("r", {1, 2}, "{\"end_after\":600}"))) == 201);
  Joiner a(f, 1);
  Joiner b(f, 2);
  f.run(300'000);
  a.join("r", 1);
  b.join("r", 2);
  f.run(300'000);
  auto st = reg->rooms[0];
  CHECK(st->seated[0].has_value() && st->seated[1].has_value());
  // The connection drops; the server tells the match, and the seat is free for its token again.
  a.client->disconnect();
  f.run(500'000);
  CHECK(!st->seated[0].has_value() && st->seated[1].has_value());
  Joiner a2(f, 3);
  f.run(300'000);
  a2.join("r", 1);
  f.run(300'000);
  CHECK(st->seated[0].has_value() && f.gs->stats().joins_ok == 3);  // the server did not refuse the late join
  // Everyone gone: the match ends abandoned and the room is let go.
  a2.client->disconnect();
  b.client->disconnect();
  f.run(500'000);
  CHECK(st->finished && st->end == gameserver::HostedMatch::End::Abandoned);
  CHECK(f.gs->match_count() == 0);

  // The rollback adapter still refuses a join after the start (decision 0006's mechanism is separate).
  Fixture r;
  CHECK(r.status(r.call("POST", "/rooms", room_body("rb", {1, 2}))) == 201);
  r.add_player("rb", 1, 1);
  r.add_player("rb", 2, 2);
  r.run(2'000'000);
  r.players[0].session->disconnect();
  r.run(1'000'000);
  Joiner late(r, 9);
  r.run(300'000);
  late.join("rb", 1);
  r.run(500'000);
  CHECK(r.gs->stats().joins_ok == 2 && r.gs->stats().joins_failed == 1);
}

void rooms_are_bounded_by_max_seats() {
  auto reg = std::make_shared<EchoRegistry>();
  gameserver::GameServerConfig cfg;
  cfg.match_factory = echo_factory(reg);
  cfg.max_seats = gameserver::kMaxSeatsLimit;
  cfg.transport.max_connections = 4;  // too small: create() must raise it for every seat (D4)
  Fixture f(std::move(cfg));
  std::vector<int> tokens;
  for (int i = 1; i <= 64; ++i) tokens.push_back(i);
  std::vector<int> toobig = tokens;
  toobig.push_back(65);
  CHECK(f.status(f.call("POST", "/rooms", room_body("big", tokens))) == 201);
  CHECK(f.status(f.call("POST", "/rooms", room_body("toobig", toobig))) == 400);
  // Every one of the 64 seats can connect and join.
  std::vector<std::unique_ptr<Joiner>> js;
  for (int i = 0; i < 64; ++i) js.push_back(std::make_unique<Joiner>(f, static_cast<std::uint8_t>(i + 1)));
  f.run(1'000'000);
  for (int i = 0; i < 64; ++i) js[static_cast<std::size_t>(i)]->join("big", i + 1);
  f.run(1'000'000);
  CHECK(f.gs->stats().joins_ok == 64);
  CHECK(f.gs->transport().connection_count() == 64);
  CHECK(reg->rooms[0]->seats == 64);
  // The default is still 16, for either kind of factory.
  std::vector<int> seventeen;
  for (int i = 1; i <= 17; ++i) seventeen.push_back(i);
  Fixture d;
  CHECK(d.status(d.call("POST", "/rooms", room_body("d", seventeen))) == 400);
  auto reg2 = std::make_shared<EchoRegistry>();
  gameserver::GameServerConfig cfg2;
  cfg2.match_factory = echo_factory(reg2);
  Fixture d2(std::move(cfg2));
  CHECK(d2.status(d2.call("POST", "/rooms", room_body("d", seventeen))) == 400);
}

void rollback_games_are_still_limited_to_16_seats() {
  // A simulation that claims 17 players: the rollback protocol's own shape check
  // refuses it, whatever max_seats allows. Only hosted matches use the higher limit.
  struct WideSim final : session::Simulation {
    std::size_t player_count() const override { return 17; }
    std::size_t input_size() const override { return 2; }
    void step(session::Frame, std::span<const std::uint8_t>) override {}
    void snapshot(std::vector<std::uint8_t>& out) const override { out.clear(); }
    bool restore(std::span<const std::uint8_t>) override { return true; }
    std::uint64_t hash() const override { return 0; }
  };
  gameserver::GameServerConfig cfg;
  cfg.max_seats = gameserver::kMaxSeatsLimit;
  cfg.factory = [](std::size_t, const json::Value&) -> std::unique_ptr<session::Simulation> {
    return std::make_unique<WideSim>();
  };
  Fixture f(std::move(cfg));
  std::vector<int> tokens;
  for (int i = 1; i <= 17; ++i) tokens.push_back(i);
  CHECK(f.status(f.call("POST", "/rooms", room_body("wide", tokens))) == 400);
  CHECK(f.gs->match_count() == 0);
}

void the_server_wakes_when_the_match_asks() {
  Fixture f;
  CHECK(!f.gs->next_wake());  // nothing asks
  CHECK(f.status(f.call("POST", "/rooms", room_body("rb", {1, 2}))) == 201);
  f.add_player("rb", 1, 1);
  f.add_player("rb", 2, 2);
  f.run(1'000'000);
  CHECK(!f.gs->next_wake());  // a rollback match asks for nothing

  auto reg = std::make_shared<EchoRegistry>();
  gameserver::GameServerConfig cfg;
  cfg.match_factory = echo_factory(reg);
  Fixture h(std::move(cfg));
  CHECK(!h.gs->next_wake());
  CHECK(h.status(h.call("POST", "/rooms", room_body("w1", {1, 2}))) == 201);
  CHECK(!h.gs->next_wake());  // not started: no preference yet
  Joiner a(h, 1);
  h.run(300'000);
  a.join("w1", 1);
  h.run(300'000);
  auto st = reg->rooms[0];
  CHECK(st->started);
  auto w = h.gs->next_wake();
  CHECK(w && *w == st->next_step);
  // A second match that wants to wake sooner wins.
  CHECK(h.status(h.call("POST", "/rooms", room_body("w2", {3, 4}))) == 201);
  Joiner b(h, 2);
  h.run(300'000);
  b.join("w2", 3);
  h.run(300'000);
  auto st2 = reg->rooms[1];
  CHECK(st2->started);
  w = h.gs->next_wake();
  CHECK(w && *w == std::min(st->next_step, st2->next_step));
}

}  // namespace

int main() {
  a_short_secret_or_no_factory_is_refused();
  creating_a_game_and_playing_it();
  the_room_view_shows_options_and_no_tokens();
  many_matches_at_once_and_capacity();
  every_seat_of_every_match_can_connect();
  the_control_api_needs_the_secret_and_checks_its_input();
  only_the_right_token_gets_a_seat();
  bad_joiners_are_closed();
  a_finished_match_reports_its_result();
  a_finished_match_lets_go_once_the_clients_have_the_end();
  registration_is_repeated_and_authenticated();
  registration_lists_the_rooms_held();
  results_are_retried_and_then_dropped();
  a_slow_resolver_does_not_stop_the_matches();
  nobody_showing_up_and_everybody_leaving();
  exactly_one_factory_is_required();
  a_hosted_match_is_seated_by_token_and_reports_its_result();
  a_hosted_match_with_no_players_reports_no_show();
  a_hosted_match_lets_a_dropped_player_return();
  rooms_are_bounded_by_max_seats();
  rollback_games_are_still_limited_to_16_seats();
  the_server_wakes_when_the_match_asks();
  std::puts("gameserver_test: ok");
  return 0;
}
