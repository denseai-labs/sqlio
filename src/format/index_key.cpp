#include "format/index_key.h"

#include <cmath>
#include <cstdint>
#include <limits>

namespace sqlio {
namespace sqlite_format {
namespace {

constexpr Status kBadKey(StatusCode::kCorrupt, "an index key that is not an encoding of values");

// Class tags, in SQLite's order of storage classes.
constexpr unsigned char kNull = 0x05;
constexpr unsigned char kNegative = 0x10;
constexpr unsigned char kZero = 0x11;
constexpr unsigned char kPositive = 0x12;
constexpr unsigned char kText = 0x20;
constexpr unsigned char kBlob = 0x30;

constexpr std::uint16_t kExponentBias = 0x4000;
constexpr std::uint16_t kInfinity = 0xFFFF;  // the exponent of an infinity

unsigned char fold(unsigned char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c - 'A' + 'a') : c;
}

void put_u16(std::string* out, std::uint16_t v) {
  out->push_back(static_cast<char>(v >> 8));
  out->push_back(static_cast<char>(v & 0xFF));
}

void put_u64(std::string* out, std::uint64_t v) {
  for (int shift = 56; shift >= 0; shift -= 8) out->push_back(static_cast<char>((v >> shift) & 0xFF));
}

// A magnitude as value = mantissa * 2^(exponent - 63), the mantissa's top
// bit set (an infinity: kInfinity, 0).
struct Magnitude {
  std::uint16_t exponent = 0;  // biased
  std::uint64_t mantissa = 0;
};

Magnitude of_integer(std::uint64_t magnitude) {
  int leading = 0;
  while ((magnitude & (std::uint64_t{1} << 63)) == 0) {
    magnitude <<= 1;
    ++leading;
  }
  return Magnitude{static_cast<std::uint16_t>(kExponentBias + 63 - leading), magnitude};
}

Magnitude of_real(double magnitude) {
  if (std::isinf(magnitude)) return Magnitude{kInfinity, 0};
  int exponent = 0;
  const double fraction = std::frexp(magnitude, &exponent);  // [0.5, 1)
  // fraction * 2^64 is exact (53 significant bits) and has its top bit set.
  const auto mantissa = static_cast<std::uint64_t>(std::ldexp(fraction, 64));
  return Magnitude{static_cast<std::uint16_t>(kExponentBias + exponent - 1), mantissa};
}

void encode_number(const Value& v, std::string* out) {
  bool negative = false;
  Magnitude m;
  if (v.type == Value::Type::kInteger) {
    if (v.integer == 0) {
      out->push_back(static_cast<char>(kZero));
      return;
    }
    negative = v.integer < 0;
    const std::uint64_t magnitude = negative ? std::uint64_t{0} - static_cast<std::uint64_t>(v.integer)
                                             : static_cast<std::uint64_t>(v.integer);
    m = of_integer(magnitude);
  } else {
    if (v.real == 0.0) {
      out->push_back(static_cast<char>(kZero));
      return;
    }
    negative = v.real < 0;
    m = of_real(std::fabs(v.real));
  }
  out->push_back(static_cast<char>(negative ? kNegative : kPositive));
  // A larger magnitude sorts lower among negative numbers: complemented.
  put_u16(out, negative ? static_cast<std::uint16_t>(~m.exponent) : m.exponent);
  put_u64(out, negative ? ~m.mantissa : m.mantissa);
}

void encode_bytes(std::string_view bytes, std::string* out) {
  for (const char c : bytes) {
    out->push_back(c);
    if (c == '\0') out->push_back(static_cast<char>(0xFF));
  }
  out->push_back('\0');
  out->push_back('\0');
}

// NOCASE (sqlite3StrNICmp): letters folded up to the first NUL, which is
// kept; after it only the length counts.
void encode_nocase(const std::string& text, std::string* out) {
  std::size_t i = 0;
  for (; i < text.size() && text[i] != '\0'; ++i) out->push_back(static_cast<char>(fold(static_cast<unsigned char>(text[i]))));
  if (i == text.size()) {
    out->push_back('\0');
    out->push_back('\0');
    return;
  }
  out->push_back('\0');
  out->push_back(static_cast<char>(0xFF));
  put_u64(out, text.size());
}

void encode_value(const Value& v, Collation collation, std::string* out) {
  switch (v.type) {
    case Value::Type::kNull:
      out->push_back(static_cast<char>(kNull));
      return;
    case Value::Type::kReal:
      if (std::isnan(v.real)) {
        out->push_back(static_cast<char>(kNull));
        return;
      }
      encode_number(v, out);
      return;
    case Value::Type::kInteger:
      encode_number(v, out);
      return;
    case Value::Type::kText:
      out->push_back(static_cast<char>(kText));
      if (collation == Collation::kNocase) {
        encode_nocase(v.bytes, out);
      } else if (collation == Collation::kRtrim) {
        std::size_t n = v.bytes.size();
        while (n > 0 && v.bytes[n - 1] == ' ') --n;
        encode_bytes(std::string_view(v.bytes).substr(0, n), out);
      } else {
        encode_bytes(v.bytes, out);
      }
      return;
    case Value::Type::kBlob:
      out->push_back(static_cast<char>(kBlob));
      encode_bytes(v.bytes, out);
      return;
  }
}

// Reads one value's encoding at *pos (its bytes complemented for DESC).
class Reader {
 public:
  Reader(std::string_view key, std::size_t pos, bool complement) : key_(key), pos_(pos), complement_(complement) {}
  bool byte(unsigned char* b) {
    if (pos_ >= key_.size()) return false;
    const auto raw = static_cast<unsigned char>(key_[pos_++]);
    *b = complement_ ? static_cast<unsigned char>(~raw) : raw;
    return true;
  }
  bool u64(std::uint64_t* v) {
    *v = 0;
    for (int i = 0; i < 8; ++i) {
      unsigned char b = 0;
      if (!byte(&b)) return false;
      *v = (*v << 8) | b;
    }
    return true;
  }
  // Escaped bytes through their 0x00 0x00 end; for NOCASE, a 0x00 0xFF then
  // ends the text too, followed by its length.
  bool bytes(std::string* out, bool nocase) {
    for (;;) {
      unsigned char b = 0;
      if (!byte(&b)) return false;
      if (b != 0) {
        out->push_back(static_cast<char>(b));
        continue;
      }
      unsigned char next = 0;
      if (!byte(&next)) return false;
      if (next == 0) return true;
      if (next != 0xFF) return false;
      out->push_back('\0');
      if (!nocase) continue;
      std::uint64_t length = 0;
      if (!u64(&length) || length < out->size() || length > (std::uint64_t{1} << 40)) return false;
      out->resize(static_cast<std::size_t>(length), '\0');
      return true;
    }
  }
  std::size_t pos() const noexcept { return pos_; }

 private:
  std::string_view key_;
  std::size_t pos_;
  bool complement_;
};

bool decode_number(Reader& r, bool negative, Value* out) {
  unsigned char hi = 0;
  unsigned char lo = 0;
  std::uint64_t mantissa = 0;
  if (!r.byte(&hi) || !r.byte(&lo) || !r.u64(&mantissa)) return false;
  auto exponent = static_cast<std::uint16_t>((hi << 8) | lo);
  if (negative) {
    exponent = static_cast<std::uint16_t>(~exponent);
    mantissa = ~mantissa;
  }
  if (exponent == kInfinity) {
    *out = Value::of_real(negative ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity());
    return true;
  }
  if ((mantissa >> 63) == 0) return false;
  const int e = static_cast<int>(exponent) - kExponentBias;  // value = mantissa * 2^(e - 63)
  if (e >= 0 && e <= 63) {
    const int shift = 63 - e;
    const std::uint64_t low = shift == 0 ? 0 : (mantissa & ((std::uint64_t{1} << shift) - 1));
    if (low == 0) {
      const std::uint64_t magnitude = mantissa >> shift;
      if (!negative && magnitude <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        *out = Value::of_integer(static_cast<std::int64_t>(magnitude));
        return true;
      }
      if (negative && magnitude <= (std::uint64_t{1} << 63)) {
        *out = Value::of_integer(static_cast<std::int64_t>(std::uint64_t{0} - magnitude));
        return true;
      }
    }
  }
  const double magnitude = std::ldexp(static_cast<double>(mantissa), e - 63);
  *out = Value::of_real(negative ? -magnitude : magnitude);
  return true;
}

}  // namespace

std::string encode_index_key(const std::vector<Value>& values, const std::vector<KeyColumn>& columns) {
  std::string key;
  for (std::size_t i = 0; i < values.size(); ++i) {
    const KeyColumn column = i < columns.size() ? columns[i] : KeyColumn{};
    const std::size_t start = key.size();
    encode_value(values[i], column.collation, &key);
    if (column.descending) {
      for (std::size_t j = start; j < key.size(); ++j) key[j] = static_cast<char>(~static_cast<unsigned char>(key[j]));
    }
  }
  return key;
}

Result<std::vector<Value>> decode_index_key(std::string_view key, const std::vector<KeyColumn>& columns) {
  std::vector<Value> values;
  std::size_t pos = 0;
  while (pos < key.size()) {
    const KeyColumn column = values.size() < columns.size() ? columns[values.size()] : KeyColumn{};
    Reader r(key, pos, column.descending);
    unsigned char tag = 0;
    if (!r.byte(&tag)) return kBadKey;
    Value v = Value::null();
    switch (tag) {
      case kNull: break;
      case kZero: v = Value::of_integer(0); break;
      case kNegative:
      case kPositive:
        if (!decode_number(r, tag == kNegative, &v)) return kBadKey;
        break;
      case kText:
      case kBlob: {
        std::string bytes;
        if (!r.bytes(&bytes, tag == kText && column.collation == Collation::kNocase)) return kBadKey;
        v = tag == kText ? Value::of_text(std::move(bytes)) : Value::of_blob(std::move(bytes));
        break;
      }
      default:
        return kBadKey;
    }
    values.push_back(std::move(v));
    pos = r.pos();
  }
  return values;
}

std::optional<std::string> prefix_end(std::string prefix) {
  while (!prefix.empty() && static_cast<unsigned char>(prefix.back()) == 0xFF) prefix.pop_back();
  if (prefix.empty()) return std::nullopt;
  prefix.back() = static_cast<char>(static_cast<unsigned char>(prefix.back()) + 1);
  return prefix;
}

}  // namespace sqlite_format
}  // namespace sqlio
