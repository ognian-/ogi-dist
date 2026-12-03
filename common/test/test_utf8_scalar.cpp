// Independent Original C351 fixture. Public contract only; author execution 0.
#include <ogi/utf8_scalar.hpp>

// The fixture needs no additional hosted C++ headers. Ordinary libc reporting
// remains available in the host test executable.
extern "C" int printf(const char*, ...);

namespace {
using namespace ogi;

unsigned long checks = 0;
unsigned long decode_calls = 0;
unsigned long encode_calls = 0;
int failures = 0;

void require(bool condition, const char* label, unsigned long a = 0,
             unsigned long b = 0) {
  ++checks;
  if (condition) return;
  ++failures;
  if (failures <= 24)
    printf("UTF8 failure: %s (%lu, %lu)\n", label, a, b);
}

constexpr size_t maximum_size = ~size_t{0};
constexpr uintptr_t maximum_address = ~uintptr_t{0};

struct answer {
  utf8_status status;
  uint32_t payload;
  uint32_t minimum;
  uint32_t maximum;
  size_t consumed;
};

constexpr answer bad{utf8_status::invalid, 0, 0, 0, 0};
constexpr answer missing{utf8_status::absent, 0, 0, 0, 0};

constexpr answer matched(uint32_t value, size_t bytes) {
  return {utf8_status::matched, value, value, value, bytes};
}

constexpr utf8_scalar marker() {
  // Every byte in value is ASCII 'A', independently of native byte order.
  return {0x41414141u, maximum_size - 19, 0xB1B2B3B4u, 0xC1C2C3C4u};
}

bool same_fields(const utf8_scalar& a, const utf8_scalar& b) {
  return a.value == b.value && a.end == b.end &&
         a.minimum == b.minimum && a.maximum == b.maximum;
}

void check_decode(span<const char> left, span<const char> right, size_t first,
                  const answer& expected, const char* label) {
  struct guarded_output {
    uint32_t before;
    utf8_scalar out;
    uint32_t after;
  } storage{0x12345678u, marker(), 0x87654321u};
  ++decode_calls;
  const auto status = decode_utf8_scalar(left, right, first, storage.out);
  require(status == expected.status, label, decode_calls,
          static_cast<unsigned long>(status));
  require(storage.before == 0x12345678u && storage.after == 0x87654321u,
          "decode output extent", decode_calls);
  if (expected.status == utf8_status::matched ||
      expected.status == utf8_status::incomplete) {
    require(storage.out.value == expected.payload, "decode payload", decode_calls,
            storage.out.value);
    require(storage.out.end == first + expected.consumed, "absolute decode end",
            decode_calls, static_cast<unsigned long>(storage.out.end));
    require(storage.out.minimum == expected.minimum, "decode exact minimum",
            decode_calls, storage.out.minimum);
    require(storage.out.maximum == expected.maximum, "decode exact maximum",
            decode_calls, storage.out.maximum);
  } else {
    require(same_fields(storage.out, marker()), "absent/invalid staged output",
            decode_calls);
  }
}

// Arithmetic oracle: a UTF-8 payload is a base-64 numeral. Unknown continuation
// digits span an inclusive interval. Intersect that interval with the legal
// scalar range of its lead family. This uses no production encoder/decoder.
answer prefix_answer(const unsigned char* bytes, size_t count) {
  if (count == 0) return missing;
  const uint32_t lead = bytes[0];
  if (lead < 128) return matched(lead, 1);
  size_t width = 0;
  uint32_t payload = 0;
  uint32_t scalar_low = 0;
  uint32_t scalar_high = 0;
  if (lead >= 0xC2 && lead <= 0xDF) {
    width = 2;
    payload = lead - 0xC0;
    scalar_low = 0x80;
    scalar_high = 0x7FF;
  } else if (lead >= 0xE0 && lead <= 0xEF) {
    width = 3;
    payload = lead - 0xE0;
    scalar_low = 0x800;
    scalar_high = lead == 0xED ? 0xD7FF : 0xFFFF;
  } else if (lead >= 0xF0 && lead <= 0xF4) {
    width = 4;
    payload = lead - 0xF0;
    scalar_low = 0x10000;
    scalar_high = 0x10FFFF;
  } else {
    return bad;
  }
  const size_t present = count < width ? count : width;
  for (size_t i = 1; i < present; ++i) {
    if (bytes[i] < 128 || bytes[i] > 191) return bad;
    payload = payload * 64 + (bytes[i] - 128);
  }
  uint32_t choices = 1;
  for (size_t i = present; i < width; ++i) choices *= 64;
  uint32_t low = payload * choices;
  uint32_t high = low + choices - 1;
  if (low < scalar_low) low = scalar_low;
  if (high > scalar_high) high = scalar_high;
  if (low > high) return bad;
  if (present == width) return matched(payload, width);
  return {utf8_status::incomplete, payload, low, high, count};
}

bool is_scalar(uint32_t value) {
  return value <= 0x10FFFF && (value < 0xD800 || value > 0xDFFF);
}

// Independent quotient/remainder equations, also checked against literal rows.
size_t scalar_bytes(uint32_t value, unsigned char* bytes) {
  if (!is_scalar(value)) return 0;
  if (value < 0x80) {
    bytes[0] = static_cast<unsigned char>(value);
    return 1;
  }
  if (value < 0x800) {
    bytes[0] = static_cast<unsigned char>(0xC0 + value / 64);
    bytes[1] = static_cast<unsigned char>(0x80 + value % 64);
    return 2;
  }
  if (value < 0x10000) {
    bytes[0] = static_cast<unsigned char>(0xE0 + value / 4096);
    bytes[1] = static_cast<unsigned char>(0x80 + (value / 64) % 64);
    bytes[2] = static_cast<unsigned char>(0x80 + value % 64);
    return 3;
  }
  bytes[0] = static_cast<unsigned char>(0xF0 + value / 262144);
  bytes[1] = static_cast<unsigned char>(0x80 + (value / 4096) % 64);
  bytes[2] = static_cast<unsigned char>(0x80 + (value / 64) % 64);
  bytes[3] = static_cast<unsigned char>(0x80 + value % 64);
  return 4;
}

void exercise_sequence(const unsigned char* bytes, size_t count,
                       const answer& expected, const char* label) {
  // Distinct backing arrays rule out treating the input as one adjacent buffer.
  // The two leading bytes additionally test absolute offsets and skipped NULs.
  constexpr size_t paddings[]{0, 2};
  for (size_t padding : paddings) {
    unsigned char logical[10]{};
    if (padding) {
      logical[0] = 0xFF;
      logical[1] = 0;
    }
    for (size_t i = 0; i < count; ++i) logical[padding + i] = bytes[i];
    const size_t total = padding + count;
    for (size_t split = 0; split <= total; ++split) {
      char left[10];
      char right[10];
      unsigned char left_before[10];
      unsigned char right_before[10];
      for (size_t i = 0; i < 10; ++i) {
        left[i] = static_cast<char>(0xA7);
        right[i] = static_cast<char>(0x5B);
      }
      for (size_t i = 0; i < split; ++i)
        left[i] = static_cast<char>(logical[i]);
      for (size_t i = split; i < total; ++i)
        right[i - split] = static_cast<char>(logical[i]);
      for (size_t i = 0; i < 10; ++i) {
        left_before[i] = static_cast<unsigned char>(left[i]);
        right_before[i] = static_cast<unsigned char>(right[i]);
      }
      check_decode({split ? left : nullptr, split},
                   {total != split ? right : nullptr, total - split},
                   padding, expected, label);
      for (size_t i = 0; i < 10; ++i)
        require(static_cast<unsigned char>(left[i]) == left_before[i] &&
                    static_cast<unsigned char>(right[i]) == right_before[i],
                "decode immutable borrowed bytes", decode_calls, i);
    }
  }
}

void check_encoding(uint32_t value, const unsigned char* expected, size_t width) {
  require(utf8_scalar_bytes(value) == width, "canonical byte count", value, width);
  // Exact, insufficient and extra capacity, then deliberately huge unused
  // capacity. Only the 1..4 actual write bytes are a resource requirement.
  for (size_t trial = 0; trial <= width + 2; ++trial) {
    const size_t capacity = trial == width + 2 ? maximum_size : trial;
    unsigned char buffer[16];
    for (size_t i = 0; i < 16; ++i) buffer[i] = 0xA7;
    ++encode_calls;
    auto result = try_encode_utf8_scalar(
        value, reinterpret_cast<char*>(buffer + 4), capacity);
    const bool success = width != 0 && capacity >= width;
    require(static_cast<bool>(result) == success, "encode status", value, capacity);
    if (success) {
      if (result) require(*result == width, "encode exact returned count", value);
    } else if (!result) {
      require(result.error() == (width == 0 ? resource_errc::invalid_region
                                            : resource_errc::insufficient_bytes),
              "encode error class", value, capacity);
    }
    for (size_t i = 0; i < 16; ++i) {
      const auto want = success && i >= 4 && i < 4 + width
                            ? expected[i - 4]
                            : static_cast<unsigned char>(0xA7);
      require(buffer[i] == want, "encode atomic extent/no terminator", value, i);
    }
  }
}

struct literal_scalar {
  uint32_t value;
  size_t width;
  unsigned char bytes[4];
};

constexpr literal_scalar literals[] = {
    {0x0000, 1, {0x00}},
    {0x0001, 1, {0x01}},
    {0x0024, 1, {0x24}},
    {0x007F, 1, {0x7F}},
    {0x0080, 2, {0xC2, 0x80}},
    {0x00A2, 2, {0xC2, 0xA2}},
    {0x07FF, 2, {0xDF, 0xBF}},
    {0x0800, 3, {0xE0, 0xA0, 0x80}},
    {0x20AC, 3, {0xE2, 0x82, 0xAC}},
    {0xD7FF, 3, {0xED, 0x9F, 0xBF}},
    {0xE000, 3, {0xEE, 0x80, 0x80}},
    {0xFDD0, 3, {0xEF, 0xB7, 0x90}},
    {0xFDEF, 3, {0xEF, 0xB7, 0xAF}},
    {0xFFFE, 3, {0xEF, 0xBF, 0xBE}},
    {0xFFFF, 3, {0xEF, 0xBF, 0xBF}},
    {0x10000, 4, {0xF0, 0x90, 0x80, 0x80}},
    {0x10348, 4, {0xF0, 0x90, 0x8D, 0x88}},
    {0x1F642, 4, {0xF0, 0x9F, 0x99, 0x82}},
    {0x1FFFE, 4, {0xF0, 0x9F, 0xBF, 0xBE}},
    {0x1FFFF, 4, {0xF0, 0x9F, 0xBF, 0xBF}},
    {0x10FFFE, 4, {0xF4, 0x8F, 0xBF, 0xBE}},
    {0x10FFFF, 4, {0xF4, 0x8F, 0xBF, 0xBF}},
};

void literal_scalars() {
  for (const auto& row : literals) {
    unsigned char math[4]{};
    require(scalar_bytes(row.value, math) == row.width, "literal width oracle",
            row.value);
    for (size_t i = 0; i < row.width; ++i)
      require(math[i] == row.bytes[i], "literal byte oracle", row.value, i);
    exercise_sequence(row.bytes, row.width, matched(row.value, row.width),
                      "literal scalar");
    check_encoding(row.value, row.bytes, row.width);
    // A scalar ends before unrelated malformed bytes or a source NUL.
    unsigned char with_tail[7]{};
    for (size_t i = 0; i < row.width; ++i) with_tail[i] = row.bytes[i];
    with_tail[row.width] = 0xFF;
    with_tail[row.width + 1] = 0;
    with_tail[row.width + 2] = 0x80;
    exercise_sequence(with_tail, row.width + 3, matched(row.value, row.width),
                      "one scalar ignores later bytes");
  }
}

struct literal_prefix {
  size_t count;
  unsigned char bytes[3];
  uint32_t payload;
  uint32_t minimum;
  uint32_t maximum;
};

constexpr literal_prefix prefixes[] = {
    {1, {0xC2}, 0x02, 0x0080, 0x00BF},
    {1, {0xDF}, 0x1F, 0x07C0, 0x07FF},
    {1, {0xE0}, 0x00, 0x0800, 0x0FFF},
    {2, {0xE0, 0xA0}, 0x020, 0x0800, 0x083F},
    {2, {0xE0, 0xBF}, 0x03F, 0x0FC0, 0x0FFF},
    {1, {0xE1}, 0x01, 0x1000, 0x1FFF},
    {2, {0xEC, 0xBF}, 0x33F, 0xCFC0, 0xCFFF},
    {1, {0xED}, 0x0D, 0xD000, 0xD7FF},
    {2, {0xED, 0x9F}, 0x35F, 0xD7C0, 0xD7FF},
    {1, {0xEE}, 0x0E, 0xE000, 0xEFFF},
    {2, {0xEF, 0xBF}, 0x3FF, 0xFFC0, 0xFFFF},
    {1, {0xF0}, 0x00, 0x10000, 0x3FFFF},
    {2, {0xF0, 0x90}, 0x010, 0x10000, 0x10FFF},
    {3, {0xF0, 0x90, 0x80}, 0x400, 0x10000, 0x1003F},
    {1, {0xF1}, 0x01, 0x40000, 0x7FFFF},
    {2, {0xF1, 0x80}, 0x040, 0x40000, 0x40FFF},
    {3, {0xF3, 0xBF, 0xBF}, 0x3FFF, 0xFFFC0, 0xFFFFF},
    {1, {0xF4}, 0x04, 0x100000, 0x10FFFF},
    {2, {0xF4, 0x8F}, 0x10F, 0x10F000, 0x10FFFF},
    {3, {0xF4, 0x8F, 0xBF}, 0x43FF, 0x10FFC0, 0x10FFFF},
};

void literal_prefixes() {
  for (const auto& row : prefixes) {
    const answer want{utf8_status::incomplete, row.payload, row.minimum,
                      row.maximum, row.count};
    const answer math = prefix_answer(row.bytes, row.count);
    require(math.status == want.status && math.payload == want.payload &&
                math.minimum == want.minimum && math.maximum == want.maximum &&
                math.consumed == want.consumed,
            "literal prefix oracle", row.bytes[0], row.count);
    exercise_sequence(row.bytes, row.count, want, "literal exact viable prefix");
    // The two extrema must themselves have this literal byte prefix. The
    // interval outside either endpoint is not silently widened by round trips.
    const uint32_t endpoints[]{row.minimum, row.maximum};
    for (uint32_t endpoint : endpoints) {
      unsigned char complete[4]{};
      const size_t width = scalar_bytes(endpoint, complete);
      require(width > row.count, "prefix endpoint width", endpoint);
      for (size_t i = 0; i < row.count; ++i)
        require(complete[i] == row.bytes[i], "prefix endpoint bytes", endpoint, i);
      exercise_sequence(complete, width, matched(endpoint, width),
                        "literal prefix endpoint completion");
    }
  }
}

struct malformed {
  size_t count;
  unsigned char bytes[6];
};

constexpr malformed malformed_rows[] = {
    {1, {0x80}}, {1, {0xBF}}, {1, {0xC0}}, {1, {0xC1}},
    {1, {0xF5}}, {1, {0xFE}}, {1, {0xFF}},
    {2, {0xC0, 0x80}}, {2, {0xC1, 0xBF}},
    {2, {0xC2, 0x00}}, {2, {0xC2, 0x7F}}, {2, {0xC2, 0xC0}},
    {2, {0xE0, 0x80}}, {2, {0xE0, 0x9F}},
    {3, {0xE0, 0xA0, 0x7F}}, {3, {0xE2, 0x28, 0xA1}},
    {2, {0xED, 0xA0}}, {2, {0xED, 0xBF}},
    {3, {0xED, 0xA0, 0x80}}, {3, {0xED, 0xBF, 0xBF}},
    {2, {0xF0, 0x80}}, {2, {0xF0, 0x8F}},
    {4, {0xF0, 0x8F, 0xBF, 0xBF}},
    {2, {0xF4, 0x90}}, {4, {0xF4, 0xBF, 0xBF, 0xBF}},
    {4, {0xF5, 0x80, 0x80, 0x80}},
    {5, {0xF8, 0x88, 0x80, 0x80, 0x80}},
    {6, {0xFC, 0x84, 0x80, 0x80, 0x80, 0x80}},
    {3, {0xE1, 0x80, 0xC0}}, {3, {0xF1, 0x80, 0x7F}},
    {4, {0xF1, 0x80, 0x80, 0xFF}}, {4, {0xF0, 0x90, 0x80, 0xC0}},
};

void malformed_and_prefix_matrix() {
  for (const auto& row : malformed_rows) {
    require(prefix_answer(row.bytes, row.count).status == utf8_status::invalid,
            "literal malformed oracle", row.bytes[0], row.count);
    exercise_sequence(row.bytes, row.count, bad, "literal impossible/malformed");
  }
  // Every single byte and every ordered two-byte prefix. Exact stack objects
  // place missing EOF bytes beyond their object extents for sanitizer coverage.
  for (unsigned a = 0; a != 256; ++a) {
    const unsigned char bytes[1]{static_cast<unsigned char>(a)};
    const char left[1]{static_cast<char>(a)};
    check_decode({left, 1}, {nullptr, 0}, 0, prefix_answer(bytes, 1),
                 "all single bytes at exact EOF");
    for (unsigned b = 0; b != 256; ++b) {
      const unsigned char pair[2]{static_cast<unsigned char>(a),
                                  static_cast<unsigned char>(b)};
      const char right[1]{static_cast<char>(b)};
      check_decode({left, 1}, {right, 1}, 0, prefix_answer(pair, 2),
                   "all ordered two-byte prefixes");
    }
  }
  constexpr unsigned leads[]{0xE0, 0xE1, 0xED, 0xEE, 0xEF,
                              0xF0, 0xF1, 0xF3, 0xF4, 0xF5};
  constexpr unsigned seconds[]{0x7F, 0x80, 0x8F, 0x90,
                                0x9F, 0xA0, 0xBF, 0xC0};
  for (unsigned a : leads) {
    const char left[1]{static_cast<char>(a)};
    for (unsigned b : seconds) {
      for (unsigned c = 0; c != 256; ++c) {
        const unsigned char bytes[3]{static_cast<unsigned char>(a),
                                     static_cast<unsigned char>(b),
                                     static_cast<unsigned char>(c)};
        const char right[2]{static_cast<char>(b), static_cast<char>(c)};
        check_decode({left, 1}, {right, 2}, 0, prefix_answer(bytes, 3),
                     "bounded third-byte prefix matrix");
      }
    }
  }
}

void mathematical_scalars() {
  auto one = [](uint32_t value) {
    if (!is_scalar(value)) return;
    unsigned char bytes[4]{};
    const size_t width = scalar_bytes(value, bytes);
    check_encoding(value, bytes, width);
    exercise_sequence(bytes, width, matched(value, width),
                      "independent mathematical scalar");
  };
  for (uint32_t value = 0; value != 128; ++value) one(value);
  // A fixed bounded spread, plus all binary boundaries through the Unicode
  // domain; no randomly selected seed or wall-clock-dependent fixture.
  for (uint32_t value = 0; value <= 0x10FFFF; value += 0x1111) one(value);
  for (unsigned bit = 0; bit <= 20; ++bit) {
    const uint32_t value = uint32_t{1} << bit;
    one(value - 1);
    one(value);
    one(value + 1);
  }
  constexpr uint32_t invalids[]{0xD800, 0xD801, 0xDBFF, 0xDC00, 0xDFFE,
                                0xDFFF, 0x110000, 0x1FFFFF,
                                0x7FFFFFFF, 0xFFFFFFFF};
  const unsigned char unused[1]{0};
  for (uint32_t value : invalids) check_encoding(value, unused, 0);
}

void stream_offsets_and_borrow_overlap() {
  const char stream[]{0, '$', static_cast<char>(0xC2), static_cast<char>(0xA2),
                      static_cast<char>(0xE2), static_cast<char>(0x82),
                      static_cast<char>(0xAC), static_cast<char>(0xF0),
                      static_cast<char>(0x90), static_cast<char>(0x8D),
                      static_cast<char>(0x88), static_cast<char>(0xEF),
                      static_cast<char>(0xBF), static_cast<char>(0xBF),
                      static_cast<char>(0xFF), 'A'};
  constexpr size_t starts[]{0, 1, 2, 4, 7, 11, 14, 15, 16, 17};
  constexpr answer wants[]{matched(0, 1), matched(0x24, 1), matched(0xA2, 2),
                            matched(0x20AC, 3), matched(0x10348, 4),
                            matched(0xFFFF, 3), bad, matched(0x41, 1), missing,
                            bad};
  for (size_t split = 0; split <= sizeof(stream); ++split)
    for (size_t i = 0; i < sizeof(starts) / sizeof(starts[0]); ++i)
      check_decode({stream, split}, {stream + split, sizeof(stream) - split},
                   starts[i], wants[i], "mixed stream offset and EOF");
  const char repeated[]{static_cast<char>(0xC2), static_cast<char>(0xA2)};
  check_decode({repeated, 2}, {repeated, 2}, 0, matched(0xA2, 2),
               "identical borrowed spans first");
  check_decode({repeated, 2}, {repeated, 2}, 2, matched(0xA2, 2),
               "identical borrowed spans second");
  const char overlap[]{static_cast<char>(0xF0), static_cast<char>(0x90),
                       static_cast<char>(0x80)};
  check_decode({overlap, 2}, {overlap + 1, 2}, 0, matched(0x10400, 4),
               "partially overlapping input spans");
  check_decode({overlap, 2}, {overlap + 1, 1}, 0,
               {utf8_status::incomplete, 0x410, 0x10400, 0x1043F, 3},
               "overlapping viable prefix");
}

void decode_preflight() {
  const char ascii[1]{'A'};
  check_decode({nullptr, 0}, {nullptr, 0}, 0, missing, "empty absent");
  check_decode({nullptr, 0}, {nullptr, 0}, 1, bad, "past empty EOF");
  check_decode({nullptr, 0}, {nullptr, 0}, maximum_size, bad,
               "maximum first past empty EOF");
  check_decode({ascii, 1}, {nullptr, 0}, 1, missing, "nonempty exact EOF");
  check_decode({ascii, 1}, {nullptr, 0}, 2, bad, "nonempty past EOF");
  check_decode({nullptr, 1}, {nullptr, 0}, 1, bad, "null extent before absence");
  check_decode({ascii, 1}, {nullptr, 1}, 0, bad,
               "right invalid geometry before left match");
  check_decode({nullptr, 1}, {ascii, 1}, 1, bad,
               "left invalid geometry before right match");
  const auto terminal = reinterpret_cast<const char*>(maximum_address);
  check_decode({terminal, 1}, {nullptr, 0}, 1, bad,
               "wrapped left extent before absence");
  check_decode({ascii, 1}, {terminal, 1}, 0, bad,
               "wrapped unused right extent before match");
  // These synthetic regions are passed only when mandatory preflight must
  // reject them; neither the fixture nor a conforming callee dereferences them.
  if constexpr (sizeof(size_t) == sizeof(uintptr_t)) {
    const size_t half_plus_one = maximum_size / 2 + 1;
    const auto high = reinterpret_cast<const char*>(maximum_address - half_plus_one);
    check_decode({high, half_plus_one}, {high, half_plus_one}, 0, bad,
                 "combined count overflow");
  }

  // Rejection must happen even at EOF, or when the other span would match.
  // Object representation bytes are live; no forged object reference is made.
  for (unsigned trial = 0; trial != 6; ++trial) {
    utf8_scalar out = marker();
    const char* bytes = reinterpret_cast<const char*>(&out);
    span<const char> left{bytes, 1};
    span<const char> right{nullptr, 0};
    size_t first = 0;
    if (trial == 1) first = 1;
    if (trial == 2) left = {bytes + sizeof(out) - 1, 1};
    if (trial == 3) left = {bytes, sizeof(out)};
    if (trial == 4 || trial == 5) {
      left = {ascii, 1};
      right = {bytes, 1};
      first = trial == 5 ? 2 : 0;
    }
    ++decode_calls;
    const auto status = decode_utf8_scalar(left, right, first, out);
    require(status == utf8_status::invalid, "output/input overlap preflight", trial);
    require(same_fields(out, marker()), "output/input overlap staged fields", trial);
  }
  utf8_scalar out = marker();
  const auto empty_alias = reinterpret_cast<const char*>(&out);
  ++decode_calls;
  const auto status = decode_utf8_scalar({empty_alias, 0}, {ascii, 1}, 0, out);
  require(status == utf8_status::matched && out.value == 0x41 && out.end == 1 &&
              out.minimum == 0x41 && out.maximum == 0x41,
          "zero input extent does not overlap output");
  out = marker();
  ++decode_calls;
  const auto right_empty_status =
      decode_utf8_scalar({ascii, 1}, {empty_alias, 0}, 0, out);
  require(right_empty_status == utf8_status::matched && out.value == 0x41 &&
              out.end == 1 && out.minimum == 0x41 && out.maximum == 0x41,
          "zero right input extent does not overlap output");
}

void encode_preflight_and_by_value_alias() {
  constexpr uint32_t values[]{0, 0x80, 0x800, 0x10000};
  for (uint32_t value : values) {
    unsigned char expected[4]{};
    const size_t width = scalar_bytes(value, expected);
    ++encode_calls;
    auto null = try_encode_utf8_scalar(value, nullptr, 0);
    require(!null, "null destination refused", value);
    if (!null)
      require(null.error() == resource_errc::invalid_region,
              "null precedes insufficient capacity", value);
    ++encode_calls;
    auto null_with_capacity = try_encode_utf8_scalar(value, nullptr, maximum_size);
    require(!null_with_capacity, "null destination with capacity refused", value);
    if (!null_with_capacity)
      require(null_with_capacity.error() == resource_errc::invalid_region,
              "null with capacity has invalid-region error", value);
    char* wrapping = reinterpret_cast<char*>(maximum_address - (width - 1));
    ++encode_calls;
    auto short_result = try_encode_utf8_scalar(value, wrapping, width - 1);
    require(!short_result, "short wrapped destination refused", value);
    if (!short_result)
      require(short_result.error() == resource_errc::insufficient_bytes,
              "capacity precedes wrapped extent", value);
    ++encode_calls;
    auto overflow = try_encode_utf8_scalar(value, wrapping, width);
    require(!overflow, "actual write extent overflow refused", value);
    if (!overflow)
      require(overflow.error() == resource_errc::arithmetic_overflow,
              "actual write extent overflow error", value);
  }
  char* terminal = reinterpret_cast<char*>(maximum_address);
  ++encode_calls;
  auto nonscalar = try_encode_utf8_scalar(0xD800, terminal, 0);
  require(!nonscalar, "nonscalar wrapped destination refused");
  if (!nonscalar)
    require(nonscalar.error() == resource_errc::invalid_region,
            "nonscalar precedes capacity and extent");
  ++encode_calls;
  auto nonscalar_null = try_encode_utf8_scalar(0xFFFFFFFFu, nullptr, maximum_size);
  require(!nonscalar_null, "nonscalar null destination refused");
  if (!nonscalar_null)
    require(nonscalar_null.error() == resource_errc::invalid_region,
            "nonscalar/null consistent error");

  // The scalar is supplied by value; its own storage can be the destination.
  // Check bytes, without making an assumption about the resulting integer.
  for (const auto& row : literals) {
    uint32_t scalar_storage = row.value;
    unsigned char before[sizeof(scalar_storage)]{};
    auto* bytes = reinterpret_cast<unsigned char*>(&scalar_storage);
    for (size_t i = 0; i < sizeof(scalar_storage); ++i) before[i] = bytes[i];
    ++encode_calls;
    auto result = try_encode_utf8_scalar(scalar_storage,
        reinterpret_cast<char*>(&scalar_storage), sizeof(scalar_storage));
    require(result && *result == row.width, "by-value scalar storage alias", row.value);
    for (size_t i = 0; i < sizeof(scalar_storage); ++i)
      require(bytes[i] == (i < row.width ? row.bytes[i] : before[i]),
              "by-value scalar alias exact bytes", row.value, i);
  }
}
}  // namespace

int main() {
  literal_scalars();
  literal_prefixes();
  malformed_and_prefix_matrix();
  mathematical_scalars();
  stream_offsets_and_borrow_overlap();
  decode_preflight();
  encode_preflight_and_by_value_alias();
  printf("utf8_scalar: %lu checks, %lu decode calls, %lu encode calls; failures=%d\n",
         checks, decode_calls, encode_calls, failures);
  return failures == 0 ? 0 : 1;
}
