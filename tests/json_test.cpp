// The JSON parser and writer: what it accepts, what it must refuse, its limits,
// and that no input (random, or a valid document changed anywhere) breaks it.

#include <charconv>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>

#include "check.hpp"
#include "npk/json/json.hpp"

#if defined(__APPLE__)
#include <AvailabilityMacros.h>
#endif

// Floating std::from_chars is the reference the double branch replaced (it is
// unavailable below macOS 26). Where it is available, number_equivalence also
// compares against it live; the fixed corpus below runs on every platform.
#if !defined(__APPLE__) || (defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000)
#define NPK_FLOAT_FROM_CHARS 1
#else
#define NPK_FLOAT_FROM_CHARS 0
#endif

using namespace npk::json;

namespace {

bool ok(std::string_view t) { return parse(t).has_value(); }

void accepts() {
  CHECK(ok("null") && ok("true") && ok("false") && ok(" 0 ") && ok("-0") && ok("1.5e-3") && ok("1E+2"));
  CHECK(ok("\"\"") && ok("[]") && ok("{}") && ok("[1, 2 ,3]") && ok("{\"a\" : [ {\"b\":null} ] }"));
  CHECK(ok("\"\\u00e9\\ud83d\\ude00 \\n\\/\"") && ok("\"héllo 😀\""));
  CHECK(ok("9223372036854775807") && ok("-9223372036854775808"));
  auto v = parse("{\"name\":\"x\",\"n\":3,\"f\":2.5,\"ok\":true,\"list\":[1,2],\"nil\":null}");
  CHECK(v && v->is_object());
  CHECK(*v->find("name")->as_string() == "x");
  CHECK(*v->find("n")->as_int() == 3 && *v->find("f")->as_double() == 2.5);
  CHECK(*v->find("ok")->as_bool() && v->find("list")->as_array()->size() == 2 && v->find("nil")->is_null());
  CHECK(v->find("missing") == nullptr && !v->find("n")->as_string() && !v->find("name")->as_int());
  CHECK(*parse("1e2")->as_int() == 100);           // a double that is a whole number
  CHECK(!parse("1.5")->as_int());
  auto big = parse("9223372036854775808");          // past int64: a double
  CHECK(big && big->is_number() && !big->is_int());
  CHECK(*parse("\"\\u00e9\"")->as_string() == "\xc3\xa9");
  CHECK(*parse("\"\\ud83d\\ude00\"")->as_string() == "\xf0\x9f\x98\x80");
}

void refuses() {
  for (const char* t : {"", " ", "nul", "tru", "[1,]", "[,1]", "{\"a\":1,}", "{,}", "{\"a\"}", "{a:1}", "{'a':1}",
                        "[1 2]", "01", "1.", ".5", "+1", "-", "1e", "1e+", "0x10", "NaN", "Infinity", "[1]x", "[1] [2]",
                        "\"abc", "\"a\nb\"", "\"\\x41\"", "\"\\u12\"", "\"\\u12g4\"", "\"\\ud800\"", "\"\\udc00\"",
                        "\"\\ud800\\u0041\"", "\"\\u0000\"", "// c\n1", "/* c */ 1", "{\"a\":1,\"a\":2}", "1e999",
                        "\"\xc3\"", "\"\xc0\xaf\"", "\"\xed\xa0\x80\"", "\"\xf4\x90\x80\x80\"", "\"\xff\"", "\"\x80\""}) {
    CHECK(!ok(t));
  }
  std::string err;
  CHECK(!parse("[1,", {}, &err) && !err.empty());
}

void limits() {
  Limits l;
  l.max_depth = 4;
  CHECK(parse("[[[1]]]", l));
  CHECK(!parse("[[[[1]]]]", l));
  std::string deep(100000, '[');
  CHECK(!parse(deep));  // no stack overflow
  l = {};
  l.max_bytes = 10;
  CHECK(parse("[1,2,3,4]", l) && !parse("[1,2,3,4,5,6]", l));
  l = {};
  l.max_values = 5;
  CHECK(parse("[1,2,3,4]", l) && !parse("[1,2,3,4,5]", l));
  l = {};
  l.max_string = 8;
  CHECK(parse("\"12345678\"", l) && !parse("\"123456789\"", l) && !parse("{\"123456789\":1}", l));
  CHECK(!parse("12345678901234567890123456789012345678901234567890"));  // number too long
}

void writes() {
  Value o;
  o.set("s", "a\"b\\c\n\t\x01 é");
  o.set("i", 7);
  o.set("d", 0.5);
  o.set("b", false);
  o.set("n", nullptr);
  Value a;
  a.push_back(1);
  a.push_back("x");
  o.set("a", a);
  const std::string t = dump(o);
  CHECK(t == "{\"s\":\"a\\\"b\\\\c\\n\\t\\u0001 \xc3\xa9\",\"i\":7,\"d\":0.5,\"b\":false,\"n\":null,\"a\":[1,\"x\"]}");
  auto back = parse(t);
  CHECK(back && dump(*back) == t);
  CHECK(*back->find("s")->as_string() == "a\"b\\c\n\t\x01 \xc3\xa9");
  o.set("i", 8);  // replaces
  CHECK(*o.find("i")->as_int() == 8 && o.as_object()->size() == 6);
  CHECK(dump(Value(1.0 / 0.0)) == "null");
  CHECK(dump(Value(0.1)) == "0.10000000000000001");
  CHECK(*parse(dump(Value(0.1)))->as_double() == 0.1);
}

void garbage() {
  std::mt19937_64 rng(7);
  const std::string seed =
      "{\"a\":[1,-2.5e3,true,null,\"x\\u00e9\\ud83d\\ude00\"],\"b\":{\"c\":\"d\",\"e\":[[],{}]},\"f\":\"\xc3\xa9\"}";
  CHECK(ok(seed));
  const char alphabet[] = "{}[]\",:\\-+.eE0123456789tfnu \n\xc3\xa9\x80\xff";
  for (int i = 0; i < 200000; ++i) {
    std::string t;
    if (i % 3 == 0) {
      t.resize(rng() % 64);
      for (auto& c : t) c = alphabet[rng() % (sizeof alphabet - 1)];
    } else {
      t = seed;
      for (int k = 0, n = 1 + static_cast<int>(rng() % 4); k < n; ++k) {
        const std::size_t at = rng() % t.size();
        switch (rng() % 3) {
          case 0: t[at] = alphabet[rng() % (sizeof alphabet - 1)]; break;
          case 1: t.erase(at, 1 + rng() % 3); break;
          default: t.insert(at, 1, alphabet[rng() % (sizeof alphabet - 1)]);
        }
        if (t.empty()) t = "x";
      }
    }
    auto v = parse(t);
    if (v) {  // whatever parses writes and parses again to the same document
      auto again = parse(dump(*v));
      CHECK(again && dump(*again) == dump(*v));
    }
  }
}

// The double branch of the number parser uses a C-locale strtod (floating
// std::from_chars is unavailable below macOS 26). It must read every number to
// the same double from_chars does, and refuse exactly what from_chars refuses.
void number_equivalence() {
  // Accepted, with the exact value from_chars gives. Overflow-adjacent,
  // subnormal, rounding and past-int64 cases are the ones a fallback can get wrong.
  struct Case { const char* text; double want; };
  const Case accept[] = {
      {"1.5", 1.5}, {"-2e3", -2e3}, {"0.1", 0.1}, {"1e2", 1e2}, {"1.5e-3", 1.5e-3},
      {"1e308", 1e308}, {"1.7976931348623157e308", 1.7976931348623157e308},  // DBL_MAX
      {"2.2250738585072014e-308", 2.2250738585072014e-308},                  // DBL_MIN
      {"2.2250738585072011e-308", 2.2250738585072011e-308},                  // largest subnormal
      {"5e-324", 5e-324}, {"4.9e-324", 4.9e-324}, {"2e-323", 2e-323}, {"1e-323", 1e-323},
      {"2.4703282292062328e-324", 2.4703282292062328e-324},                  // rounds up to the smallest subnormal
      {"9223372036854775808", 9223372036854775808.0},                        // past int64: a double
      {"18446744073709551615", 18446744073709551615.0},
      {"12345678901234567890", 12345678901234567890.0},
      {"9007199254740993", 9007199254740993.0},                              // 2^53+1 rounds to 2^53
      {"0.1000000000000000055511151231257827", 0.1000000000000000055511151231257827},
      {"1.0000000000000002", 1.0000000000000002},
      {"3.14159265358979323846264338327950288", 3.14159265358979323846264338327950288},
      {"1e-300", 1e-300}, {"1e300", 1e300},
  };
  for (const Case& c : accept) {
    auto v = parse(c.text);
    CHECK(v && v->as_double() && *v->as_double() == c.want);
  }
  // Refused: overflow to infinity, and underflow to zero. (Subnormals above are kept.)
  for (const char* t : {"1e309", "-1e309", "1.7976931348623159e308", "1e999",
                        "1e-400", "-1e-400", "1e-324", "2.4703282292062327e-324",
                        "1e2147483647", "1e-2147483648"}) {
    CHECK(!parse(t));
  }
  // An exact zero with an extreme exponent is still zero (no ERANGE): accepted.
  for (const char* t : {"0e-400", "0e999", "-0e999", "0.0e-999"}) {
    auto v = parse(t);
    CHECK(v && v->as_double() && *v->as_double() == 0.0);
  }

#if NPK_FLOAT_FROM_CHARS
  // Live differential against floating std::from_chars: the corpus above and a
  // generated set of valid JSON numbers must give the same value, or both refuse.
  auto differs = [](std::string_view s) {
    double ref = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), ref);
    const bool fc_ok = r.ec == std::errc() && r.ptr == s.data() + s.size() && std::isfinite(ref);
    const auto v = parse(s);
    if (fc_ok) return !(v && v->as_double() && *v->as_double() == ref);
    return v.has_value();
  };
  for (const Case& c : accept) CHECK(!differs(c.text));
  for (const char* t : {"1e309", "-1e309", "1.7976931348623159e308", "1e999", "1e-400", "-1e-400",
                        "1e-324", "2.4703282292062327e-324", "1e2147483647", "1e-2147483648",
                        "0e-400", "0e999", "-0e999", "0.0e-999", "-0", "0"}) {
    CHECK(!differs(t));
  }
  std::mt19937_64 rng(20261212);
  for (int i = 0; i < 100000; ++i) {
    std::string s;
    if (rng() % 2) s += '-';
    if (rng() % 4 == 0) {
      s += '0';
    } else {
      s += static_cast<char>('1' + rng() % 9);
      for (int k = 0, n = static_cast<int>(rng() % 16); k < n; ++k) s += static_cast<char>('0' + rng() % 10);
    }
    if (rng() % 2) {
      s += '.';
      for (int k = 0, n = 1 + static_cast<int>(rng() % 16); k < n; ++k) s += static_cast<char>('0' + rng() % 10);
    }
    if (rng() % 2) {
      s += (rng() % 2) ? 'e' : 'E';
      int e = static_cast<int>(rng() % 801) - 400;  // -400..400: spans overflow and underflow
      if (e < 0) { s += '-'; e = -e; }
      else if (rng() % 2) s += '+';
      s += std::to_string(e);
    }
    if (s.size() > 40) continue;  // the parser's own length limit
    CHECK(!differs(s));
  }
#endif
}

}  // namespace

int main() {
  accepts();
  refuses();
  limits();
  writes();
  garbage();
  number_equivalence();
  std::puts("json_test: ok");
  return 0;
}
