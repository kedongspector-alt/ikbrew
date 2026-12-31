// SPDX-License-Identifier: GPL-3.0-or-later
//
// IOKit, as the kernel side of IOKitLib sees it: matching, properties in binary and XML
// form, iterators and connections, and the display (IOMobileFramebuffer).
//
// Based on iDroid (https://github.com/tiann/iDroid), copyright its authors, kernel/iokit.cpp,
// kernel/iokit.h, kernel/mig.cpp and kernel/mig.h at commit e4d1fbb728fe6088b3da46c5a767616730c32046.
// Changed for Brew on 2026-12-28:
// - iOS is the kernel here, so its registry stays in use. Only our own services are answered,
//   and a question that fits none of them is passed on.
// - An object is a real Mach port of the app's, given to the guest as a send right.
// - The display shows an IOSurface by its id, without a compositor or timing of its own.
// - The place of the swap id in the swap's state is looked for, as it moves between versions.
// - A service that iOS refuses to open (the power manager) is played as a connection only.
// - The XML reader no longer writes before its buffer at the tag "</>".
// - Left out: the device tree, input, storage, power, keys, audio, network and the Mac's parts.
#include "iokit.h"

#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mig_errors.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include "ikernel.h"
}

namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xe00002c7);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xe00002be);
constexpr int32_t kIOReturnIPCError = static_cast<int32_t>(0xe00002bf);

// ---- properties: what OSSerialize has, in an order that is kept ----

struct DictEntry;

struct Value {
  enum T : uint8_t { kNone, kDict, kArray, kSet, kNumber, kString, kData, kBool } t = kNone;
  uint64_t num = 0;
  uint32_t bits = 64;
  bool b = false;
  std::string s;  // string or data bytes
  std::vector<DictEntry> dict;
  std::vector<Value> arr;

  const Value* get(const char* key) const;

  // IOKit tags a double with 63 and a float with 31. Both carry a double payload.
  bool is_float() const { return bits == 63 || bits == 31; }

  // The number's value as a double.
  double real() const {
    if (is_float()) {
      double d;
      memcpy(&d, &num, 8);
      return d;
    }
    return static_cast<double>(static_cast<int64_t>(num));
  }

  // The number as an integer: a floating-point one truncated toward zero, and one out of range
  // (or NaN) the largest, which no size or count is.
  uint64_t integer() const {
    if (!is_float()) return num;
    double d = real();
    return d > -9.2e18 && d < 9.2e18 ? static_cast<uint64_t>(static_cast<int64_t>(d)) : UINT64_MAX;
  }
};

struct DictEntry {
  std::string first;
  Value second;
};

inline const Value* Value::get(const char* key) const {
  for (const auto& kv : dict)
    if (kv.first == key) return &kv.second;
  return nullptr;
}

bool equal(const Value& a, const Value& b) {
  if (a.t != b.t) {
    // a string matches data holding the same bytes (device tree properties are data)
    auto bytes = [](const Value& v, std::string* out) {
      if (v.t == Value::kString) { *out = v.s; return true; }
      if (v.t == Value::kData) {
        *out = v.s;
        while (!out->empty() && out->back() == 0) out->pop_back();
        return true;
      }
      return false;
    };
    std::string x, y;
    return bytes(a, &x) && bytes(b, &y) && x == y;
  }
  switch (a.t) {
    case Value::kNumber: return a.is_float() || b.is_float() ? a.real() == b.real() : a.num == b.num;
    case Value::kBool: return a.b == b.b;
    case Value::kString: case Value::kData: return a.s == b.s;
    case Value::kArray: case Value::kSet:
      if (a.arr.size() != b.arr.size()) return false;
      for (size_t i = 0; i < a.arr.size(); ++i)
        if (!equal(a.arr[i], b.arr[i])) return false;
      return true;
    case Value::kDict:
      if (a.dict.size() != b.dict.size()) return false;
      for (const auto& kv : a.dict) {
        const Value* o = b.get(kv.first.c_str());
        if (!o || !equal(kv.second, *o)) return false;
      }
      return true;
    default: return true;
  }
}

// OSSerializeBinary.
class BinParser {
 public:
  BinParser(const uint8_t* p, size_t n) : p_(p), n_(n) {}
  bool parse(Value* out) {
    if (n_ < 4 || (p_[0] != 0xd3 && p_[0] != 0xd4)) return false;
    pos_ = 4;
    bool end;
    return one(out, &end);
  }

 private:
  bool word(uint32_t* w) {
    if (pos_ + 4 > n_) return false;
    memcpy(w, p_ + pos_, 4);
    pos_ += 4;
    return true;
  }
  bool one(Value* v, bool* end, int depth = 0) {
    if (depth > 64) return false;
    uint32_t key;
    if (!word(&key)) return false;
    uint32_t type = key & 0x7F000000u, len = key & 0x00FFFFFFu;
    *end = key & 0x80000000u;
    size_t padded = (len + 3) & ~3u;
    size_t my_index = objs_.size();
    objs_.emplace_back();
    switch (type) {
      case 0x01000000: case 0x02000000: case 0x03000000: {
        v->t = type == 0x01000000 ? Value::kDict : type == 0x02000000 ? Value::kArray : Value::kSet;
        bool e = len == 0;
        while (!e) {
          if (v->t == Value::kDict) {
            Value k;
            bool ke;
            if (!one(&k, &ke, depth + 1)) return false;
            Value val;
            if (!one(&val, &e, depth + 1)) return false;
            std::string ks = k.s;
            if (k.t == Value::kString && !ks.empty() && ks.back() == 0) ks.pop_back();
            v->dict.emplace_back(ks, std::move(val));
          } else {
            Value val;
            if (!one(&val, &e, depth + 1)) return false;
            v->arr.push_back(std::move(val));
          }
        }
        break;
      }
      case 0x04000000:  // number: len = bits, 8 bytes follow
        if (pos_ + 8 > n_) return false;
        v->t = Value::kNumber;
        v->bits = len;
        memcpy(&v->num, p_ + pos_, 8);
        pos_ += 8;
        break;
      case 0x08000000:  // symbol (length includes the NUL)
        if (pos_ + padded > n_) return false;
        v->t = Value::kString;
        v->s.assign(reinterpret_cast<const char*>(p_ + pos_), len ? len - 1 : 0);
        pos_ += padded;
        break;
      case 0x09000000:  // string
      case 0x0A000000:  // data
        if (pos_ + padded > n_) return false;
        v->t = type == 0x09000000 ? Value::kString : Value::kData;
        v->s.assign(reinterpret_cast<const char*>(p_ + pos_), len);
        pos_ += padded;
        break;
      case 0x0B000000:
        v->t = Value::kBool;
        v->b = len != 0;
        break;
      case 0x0C000000:  // reference to an earlier object
        if (len >= my_index) return false;
        *v = objs_[len];
        objs_.pop_back();
        return true;
      default:
        return false;
    }
    objs_[my_index] = *v;
    return true;
  }
  const uint8_t* p_;
  size_t n_, pos_ = 0;
  std::vector<Value> objs_;
};

void ser(std::vector<uint8_t>& o, const Value& v, bool last) {
  auto word = [&](uint32_t w) { o.insert(o.end(), reinterpret_cast<uint8_t*>(&w), reinterpret_cast<uint8_t*>(&w) + 4); };
  auto bytes = [&](const void* p, size_t n) {
    o.insert(o.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
    while (o.size() & 3) o.push_back(0);
  };
  uint32_t e = last ? 0x80000000u : 0;
  switch (v.t) {
    case Value::kDict: {
      word(0x01000000u | e | static_cast<uint32_t>(v.dict.size()));
      for (size_t i = 0; i < v.dict.size(); ++i) {
        word(0x08000000u | static_cast<uint32_t>(v.dict[i].first.size() + 1));
        bytes(v.dict[i].first.c_str(), v.dict[i].first.size() + 1);
        ser(o, v.dict[i].second, i + 1 == v.dict.size());
      }
      break;
    }
    case Value::kArray: case Value::kSet:
      word((v.t == Value::kArray ? 0x02000000u : 0x03000000u) | e | static_cast<uint32_t>(v.arr.size()));
      for (size_t i = 0; i < v.arr.size(); ++i) ser(o, v.arr[i], i + 1 == v.arr.size());
      break;
    case Value::kNumber:
      word(0x04000000u | e | v.bits);
      bytes(&v.num, 8);
      break;
    case Value::kString:
      word(0x09000000u | e | static_cast<uint32_t>(v.s.size()));
      bytes(v.s.data(), v.s.size());
      break;
    case Value::kData:
      word(0x0A000000u | e | static_cast<uint32_t>(v.s.size()));
      bytes(v.s.data(), v.s.size());
      break;
    case Value::kBool:
      word(0x0B000000u | e | (v.b ? 1 : 0));
      break;
    default:
      word(0x0A000000u | e);
      break;
  }
}

std::vector<uint8_t> serialize(const Value& v) {
  std::vector<uint8_t> o = {0xd3, 0, 0, 0};
  ser(o, v, true);
  return o;
}

// IOKit's XML (OSSerialize): no plist wrapper.
void xml(std::string& o, const Value& v) {
  auto esc = [&](const std::string& s) {
    for (char ch : s) {
      if (ch == '<') o += "&lt;";
      else if (ch == '>') o += "&gt;";
      else if (ch == '&') o += "&amp;";
      else o += ch;
    }
  };
  static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  switch (v.t) {
    case Value::kDict:
      o += "<dict>";
      for (const auto& kv : v.dict) {
        o += "<key>";
        esc(kv.first);
        o += "</key>";
        xml(o, kv.second);
      }
      o += "</dict>";
      break;
    case Value::kArray: case Value::kSet:
      o += v.t == Value::kArray ? "<array>" : "<set>";
      for (const auto& x : v.arr) xml(o, x);
      o += v.t == Value::kArray ? "</array>" : "</set>";
      break;
    case Value::kNumber: {
      char b[64];
      snprintf(b, sizeof b, "<integer size=\"%u\">0x%llx</integer>", v.bits, (unsigned long long)v.num);
      o += b;
      break;
    }
    case Value::kString: o += "<string>"; esc(v.s); o += "</string>"; break;
    case Value::kBool: o += v.b ? "<true/>" : "<false/>"; break;
    case Value::kData: {
      o += "<data>";
      const auto* d = reinterpret_cast<const uint8_t*>(v.s.data());
      size_t n = v.s.size();
      for (size_t i = 0; i < n; i += 3) {
        uint32_t x = d[i] << 16 | (i + 1 < n ? d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        o += kB64[(x >> 18) & 63];
        o += kB64[(x >> 12) & 63];
        o += i + 1 < n ? kB64[(x >> 6) & 63] : '=';
        o += i + 2 < n ? kB64[x & 63] : '=';
      }
      o += "</data>";
      break;
    }
    default: break;
  }
}

// A small XML reader for matching dictionaries.
class XmlParser {
 public:
  explicit XmlParser(const std::string& s) : s_(s) {}
  bool parse(Value* v) { skip(); return value(v); }

 private:
  void skip() { while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\n' || s_[p_] == '\t' || s_[p_] == '\r')) ++p_; }
  bool tag(std::string* name, bool* close, bool* empty) {
    skip();
    if (p_ >= s_.size() || s_[p_] != '<') return false;
    size_t e = s_.find('>', p_);
    if (e == std::string::npos) return false;
    std::string t = s_.substr(p_ + 1, e - p_ - 1);
    p_ = e + 1;
    *close = !t.empty() && t[0] == '/';
    *empty = !t.empty() && t.back() == '/';
    if (*close) t = t.substr(1);
    if (*empty && !t.empty()) t.pop_back();  // "</>" is both, and has one slash
    size_t sp = t.find_first_of(" \t");
    *name = sp == std::string::npos ? t : t.substr(0, sp);
    return true;
  }
  std::string text() {
    size_t e = s_.find('<', p_);
    if (e == std::string::npos) {
      std::string t = s_.substr(p_);
      p_ = s_.size();
      return t;
    }
    std::string t = s_.substr(p_, e - p_);
    p_ = e;
    std::string r;
    for (size_t i = 0; i < t.size(); ++i) {
      if (t[i] == '&') {
        if (!t.compare(i, 4, "&lt;")) { r += '<'; i += 3; continue; }
        if (!t.compare(i, 4, "&gt;")) { r += '>'; i += 3; continue; }
        if (!t.compare(i, 5, "&amp;")) { r += '&'; i += 4; continue; }
        if (!t.compare(i, 6, "&quot;")) { r += '"'; i += 5; continue; }
        if (!t.compare(i, 6, "&apos;")) { r += '\''; i += 5; continue; }
      }
      r += t[i];
    }
    return r;
  }
  bool value(Value* v, int depth = 0) {
    if (depth > 64) return false;
    std::string name;
    bool close, empty;
    if (!tag(&name, &close, &empty) || close) return false;
    if (name == "true" || name == "false") {
      if (!empty) {
        std::string n2;
        bool c2, e2;
        if (!tag(&n2, &c2, &e2) || !c2 || n2 != name) return false;
      }
      v->t = Value::kBool;
      v->b = name == "true";
      return true;
    }
    if (name == "dict" || name == "array" || name == "set") {
      v->t = name == "dict" ? Value::kDict : name == "array" ? Value::kArray : Value::kSet;
      if (empty) return true;
      while (true) {
        size_t save = p_;
        std::string n2;
        bool c2, e2;
        if (!tag(&n2, &c2, &e2)) return false;
        if (c2) return n2 == name;
        if (v->t == Value::kDict) {
          if (n2 != "key" || e2) return false;
          std::string k = text();
          if (!tag(&n2, &c2, &e2) || !c2 || n2 != "key") return false;
          Value val;
          if (!value(&val, depth + 1)) return false;
          v->dict.emplace_back(k, std::move(val));
        } else {
          p_ = save;
          Value val;
          if (!value(&val, depth + 1)) return false;
          v->arr.push_back(std::move(val));
        }
      }
    }
    std::string t = empty ? std::string() : text();
    if (!empty) {
      std::string n2;
      bool c2, e2;
      if (!tag(&n2, &c2, &e2) || !c2 || n2 != name) return false;
    }
    if (name == "string") { v->t = Value::kString; v->s = t; return true; }
    if (name == "integer") {
      if (t.empty()) return false;
      char* end = nullptr;
      errno = 0;
      const uint64_t num = strtoull(t.c_str(), &end, 0);
      if (end == t.c_str() || errno == ERANGE ||
          t.find_first_not_of(" \t\r\n", static_cast<size_t>(end - t.c_str())) != std::string::npos)
        return false;
      v->t = Value::kNumber;
      v->num = num;
      return true;
    }
    if (name == "data") {
      v->t = Value::kData;
      uint32_t acc = 0;
      int nbits = 0;
      for (char ch : t) {
        const char* k = strchr("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/", ch);
        if (!k || !ch) continue;
        acc = acc << 6 | static_cast<uint32_t>(k - "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/");
        nbits += 6;
        if (nbits >= 8) { nbits -= 8; v->s += static_cast<char>((acc >> nbits) & 0xFF); }
      }
      return true;
    }
    v->t = Value::kString;
    v->s = t;
    return true;
  }
  const std::string& s_;
  size_t p_ = 0;
};

bool parse_matching(const std::string& s, Value* m) {
  if (!s.empty() && (static_cast<uint8_t>(s[0]) == 0xd3 || static_cast<uint8_t>(s[0]) == 0xd4))
    return BinParser(reinterpret_cast<const uint8_t*>(s.data()), s.size()).parse(m);
  return XmlParser(s).parse(m);
}

std::string describe(const Value& m) {
  std::string x;
  xml(x, m);
  return x.size() > 300 ? x.substr(0, 300) + "..." : x;
}

// Property bytes as io_registry_entry_get_property_bytes returns them.
bool prop_bytes(const Value& v, std::string* out) {
  switch (v.t) {
    case Value::kData: *out = v.s; return true;
    case Value::kString: *out = v.s; out->push_back(0); return true;
    case Value::kNumber: out->assign(reinterpret_cast<const char*>(&v.num), v.bits <= 32 ? 4 : 8); return true;
    // OSBoolean's bytes: "Yes" or "No" with the NUL, as XNU makes them.
    case Value::kBool: out->assign(v.b ? "Yes\0" : "No\0", v.b ? 4 : 3); return true;
    default: return false;
  }
}

Value number(uint64_t n, uint32_t bits) {
  Value v;
  v.t = Value::kNumber;
  v.num = n;
  v.bits = bits;
  return v;
}

Value text(const char* s) {
  Value v;
  v.t = Value::kString;
  v.s = s;
  return v;
}

Value boolean(bool b) {
  Value v;
  v.t = Value::kBool;
  v.b = b;
  return v;
}

Value data(std::string bytes) {
  Value v;
  v.t = Value::kData;
  v.s = std::move(bytes);
  return v;
}

Value dictionary(std::vector<DictEntry> entries) {
  Value v;
  v.t = Value::kDict;
  v.dict = std::move(entries);
  return v;
}

// ---- our services ----

struct Node {
  std::string name, cls;
  std::vector<std::string> chain;  // its classes, most derived first
  size_t own;                      // so many of them are of this service alone
  uint64_t id;
  Value props;
  uint32_t port = 0;               // once somebody asked for it
};

// kStandIn: connected to a service of iOS's. kNotifier: somebody signed up for news of the power.
enum class Kind { kNode, kIterator, kConnection, kStandIn, kNotifier };

struct Object {
  Kind kind;
  size_t node = 0;            // what it is, or is connected to
  std::vector<size_t> items;  // an iterator's nodes
  size_t next = 0;
  std::string cls;            // of the service a stand-in is for
  uint32_t wake = 0, service = 0;  // where a notifier's news goes, and whom it is from
  uint64_t refs[8] = {};           // what IOKitLib wants to find in it
};

std::mutex g_lock;  // everything below
ik_panel g_panel;
bool g_panel_on = true;
int g_frames = 0;
std::vector<Node> g_nodes;
std::map<uint32_t, Object> g_objects;  // by the name of their port in this process
uint32_t g_main_port = 0;              // where iOS takes requests that are about no object yet

bool conforms(const Node& n, const std::string& cls) {
  return std::find(n.chain.begin(), n.chain.end(), cls) != n.chain.end();
}

bool prop_match(const Value& props, const Value& want) {
  for (const auto& kv : want.dict) {
    const Value* have = props.get(kv.first.c_str());
    if (!have || !equal(*have, kv.second)) return false;
  }
  return true;
}

bool matches(const Node& n, const Value& m) {
  if (m.t != Value::kDict || m.dict.empty()) return false;
  if (const Value* v = m.get("IOProviderClass"))
    if (!conforms(n, v->s)) return false;
  if (const Value* v = m.get("IOClass"))
    if (!conforms(n, v->s)) return false;
  if (const Value* v = m.get("IONameMatch")) {
    bool any = v->t == Value::kString && v->s == n.name;
    for (const auto& x : v->arr) any = any || x.s == n.name;
    if (!any) return false;
  }
  if (const Value* v = m.get("IOPropertyMatch")) {
    if (v->t == Value::kDict && !prop_match(n.props, *v)) return false;
    if (v->t == Value::kArray) {
      bool any = false;
      for (const auto& x : v->arr) any = any || prop_match(n.props, x);
      if (!any) return false;
    }
  }
  if (const Value* v = m.get("IOPropertyExistsMatch"))
    if (v->t == Value::kString && !n.props.get(v->s.c_str())) return false;
  if (const Value* v = m.get("IORegistryEntryID"))
    if (v->num != n.id) return false;
  // These need the rest of the registry, which is iOS's.
  for (const char* k : {"IOPathMatch", "IOParentMatch", "IOResourceMatch", "IOLocationMatch"})
    if (m.get(k)) return false;
  // Any other key is a property the entry must have with the same value.
  static const char* const kSpecial[] = {
      "IOProviderClass", "IOClass", "IONameMatch", "IOPropertyMatch", "IOPropertyExistsMatch",
      "IORegistryEntryID", "IOMatchCategory", "IOProbeScore", "IOKitDebug", "IOUserClientClass",
      "IOMatchedPersonality", "IONameMatched", "IOMatchedAtBoot", "IOServiceMatchDeferred"};
  for (const auto& kv : m.dict) {
    bool special = false;
    for (const char* k : kSpecial) special = special || kv.first == k;
    if (special) continue;
    const Value* have = n.props.get(kv.first.c_str());
    if (!have || !equal(*have, kv.second)) return false;
  }
  return true;
}

// Whether a search is for a service of ours. One that names a class is ours only if the
// class is: nearly everything is an IOService, and iOS has the rest of them.
bool is_ours(const Value& m) {
  const Value* cls = m.get("IOProviderClass");
  if (!cls) cls = m.get("IOClass");
  for (const Node& n : g_nodes) {
    if (!cls && matches(n, m)) return true;
    if (cls && std::find(n.chain.begin(), n.chain.begin() + static_cast<long>(n.own), cls->s) !=
                   n.chain.begin() + static_cast<long>(n.own))
      return true;
  }
  return false;
}

std::vector<size_t> match_all(const Value& m) {
  std::vector<size_t> r;
  for (size_t i = 0; i < g_nodes.size(); ++i)
    if (matches(g_nodes[i], m)) r.push_back(i);
  return r;
}

// ---- objects: ports of this process, whose messages we answer before they are sent ----

bool give_send_right(uint32_t port) {
  const kern_return_t kr = mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
  return kr == KERN_SUCCESS || kr == KERN_UREFS_OVERFLOW;  // the guest has more of them than are counted
}

bool is_held(uint32_t port) {
  mach_port_status_t status;
  mach_msg_type_number_t words = MACH_PORT_RECEIVE_STATUS_COUNT;
  return mach_port_get_attributes(mach_task_self(), port, MACH_PORT_RECEIVE_STATUS,
                                  reinterpret_cast<mach_port_info_t>(&status), &words) != KERN_SUCCESS || status.mps_srights;
}

// Iterators and connections nobody has a right to any more. The guest lets go of them with
// calls of its own to iOS, which does not tell us.
void sweep() {
  for (auto it = g_objects.begin(); it != g_objects.end();) {
    if (it->second.kind != Kind::kNode && !is_held(it->first)) {
      if (it->second.wake) mach_port_deallocate(mach_task_self(), it->second.wake);
      if (it->second.service) mach_port_deallocate(mach_task_self(), it->second.service);
      mach_port_mod_refs(mach_task_self(), it->first, MACH_PORT_RIGHT_RECEIVE, -1);
      it = g_objects.erase(it);
    } else {
      ++it;
    }
  }
}

// The port of a new object, with a send right for the guest. 0 if there is none to be had.
uint32_t add_object(Object o) {
  static size_t sweep_at = 64;
  if (g_objects.size() >= sweep_at) {
    sweep();
    sweep_at = 2 * g_objects.size() + 64;
  }
  mach_port_t port = MACH_PORT_NULL;
  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS) return 0;
  if (!give_send_right(port)) {
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    return 0;
  }
  g_objects.insert_or_assign(port, std::move(o));
  return port;
}

uint32_t node_port(size_t node) {
  Node& n = g_nodes[node];
  if (n.port) return give_send_right(n.port) ? n.port : 0;
  Object o{Kind::kNode};
  o.node = node;
  return n.port = add_object(std::move(o));
}

uint32_t iterator_port(std::vector<size_t> nodes) {
  Object o{Kind::kIterator};
  o.items = std::move(nodes);
  return add_object(std::move(o));
}

// ---- requests and replies ----

struct Request {
  uint32_t id = 0;
  const uint8_t* data = nullptr;  // after the descriptors and the NDR record
  const uint8_t* end = nullptr;
  uint32_t nports = 0;
  uint32_t ports[8] = {};
  uint8_t kinds[8] = {};  // how each was sent
};

bool parse(const std::vector<uint8_t>& bytes, Request& rq) {
  uint32_t bits;
  memcpy(&bits, bytes.data(), 4);
  const uint8_t* p = bytes.data() + sizeof(mach_msg_header_t);
  const uint8_t* end = bytes.data() + bytes.size();
  if (bits & MACH_MSGH_BITS_COMPLEX) {
    if (end - p < 4) return false;
    uint32_t count;
    memcpy(&count, p, 4);
    p += 4;
    if (count > 64) return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (end - p < 12) return false;
      if (p[11] == MACH_MSG_PORT_DESCRIPTOR) {
        if (rq.nports < 8) {
          memcpy(&rq.ports[rq.nports], p, 4);
          rq.kinds[rq.nports] = p[10];
          ++rq.nports;
        }
        p += 12;
      } else {
        if (end - p < 16) return false;
        p += 16;  // memory, ports in memory, a guarded port
      }
    }
  }
  rq.data = end - p >= 8 ? p + 8 : end;
  rq.end = end;
  return true;
}

// Reads a request's data in order. What is missing reads as zero or empty.
class Reader {
 public:
  explicit Reader(const Request& rq) : p_(rq.data), end_(rq.end) {}
  uint32_t u32() { uint32_t v = 0; take(&v, 4); return v; }
  uint64_t u64() { uint64_t v = 0; take(&v, 8); return v; }
  std::string cstr() {  // c_string[*:N]: offset, count, bytes (count includes the NUL)
    u32();
    std::string s = inband();
    while (!s.empty() && s.back() == 0) s.pop_back();
    return s;
  }
  std::string inband() {
    const uint32_t n = u32();
    if (static_cast<uint64_t>(end_ - p_) < n) { p_ = end_; return {}; }
    std::string s(reinterpret_cast<const char*>(p_), n);
    p_ += std::min<uint64_t>((uint64_t{n} + 3) & ~uint64_t{3}, static_cast<uint64_t>(end_ - p_));
    return s;
  }

 private:
  void take(void* to, size_t n) {
    if (static_cast<size_t>(end_ - p_) < n) { p_ = end_; return; }
    memcpy(to, p_, n);
    p_ += n;
  }
  const uint8_t* p_;
  const uint8_t* end_;
};

// What a reply says: a result and data, or ports and memory with data.
struct Reply {
  int32_t ret = 0;
  std::vector<uint32_t> ports;
  bool has_memory = false;
  std::vector<uint8_t> memory;
  std::vector<uint8_t> payload;

  void append(const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    if (n) payload.insert(payload.end(), b, b + n);
  }
  void u32(uint32_t v) { append(&v, 4); }
  void u64(uint64_t v) { append(&v, 8); }
  void inband(const void* p, size_t n) {
    u32(static_cast<uint32_t>(n));
    append(p, n);
    while (payload.size() & 3) payload.push_back(0);
  }
  void cstr(const std::string& s) { u32(0); inband(s.c_str(), s.size() + 1); }
  void ool(std::vector<uint8_t> bytes) { has_memory = true; memory = std::move(bytes); }

  std::vector<uint8_t> message(uint32_t id, uint32_t local) const {
    std::vector<uint8_t> o(sizeof(mach_msg_header_t));
    const auto put = [&o](const void* p, size_t n) {
      const auto* b = static_cast<const uint8_t*>(p);
      o.insert(o.end(), b, b + n);
    };
    const uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    const bool complex = ret == 0 && (!ports.empty() || has_memory);
    if (complex) {
      const uint32_t count = static_cast<uint32_t>(ports.size()) + (has_memory ? 1 : 0);
      put(&count, 4);
      for (uint32_t name : ports) {
        const uint32_t d[3] = {name, 0, MACH_MSG_TYPE_MOVE_SEND << 16 | MACH_MSG_PORT_DESCRIPTOR << 24};
        put(d, sizeof d);
      }
      if (has_memory) {
        vm_address_t at = 0;
        if (!memory.empty() && vm_allocate(mach_task_self(), &at, memory.size(), VM_FLAGS_ANYWHERE) == KERN_SUCCESS)
          memcpy(reinterpret_cast<void*>(at), memory.data(), memory.size());
        const uint64_t address = at;
        const uint32_t d[2] = {MACH_MSG_OOL_DESCRIPTOR << 24, at ? static_cast<uint32_t>(memory.size()) : 0};
        put(&address, 8);
        put(d, sizeof d);
      }
      if (!payload.empty()) put(ndr, sizeof ndr);
    } else {
      put(ndr, sizeof ndr);
      put(&ret, 4);
    }
    put(payload.data(), payload.size());
    mach_msg_header_t head = {};
    head.msgh_bits = (complex ? MACH_MSGH_BITS_COMPLEX : 0) | MACH_MSGH_BITS(0, MACH_MSG_TYPE_MOVE_SEND_ONCE);
    head.msgh_size = static_cast<uint32_t>(o.size());
    head.msgh_local_port = local;
    head.msgh_id = static_cast<mach_msg_id_t>(id + 100);
    memcpy(o.data(), &head, sizeof head);
    return o;
  }
};

// ---- the display ----

constexpr uint32_t kFirstSwap = 0x0B1E0000;  // a number unlike any other in the swap's state
uint32_t g_swap = kFirstSwap;

// The state IOMobileFramebuffer.framework builds between SwapBegin and SwapEnd holds the
// swap's id and after it the IOSurface id of each of the 4 layers. The id is at 0x98 in iOS
// 27.2.1 and 0x40 further in macOS 27.3; it is looked for where it is in neither place.
size_t swap_id_at(const std::string& state, uint32_t id) {
  const auto is_at = [&](size_t at) {
    return at + 20 <= state.size() && memcmp(state.data() + at, &id, 4) == 0;
  };
  for (size_t at : {size_t{0x98}, size_t{0xd8}})
    if (is_at(at)) return at;
  for (size_t at = 0; at + 20 <= state.size(); at += 4)
    if (is_at(at)) return at;
  return std::string::npos;
}

thread_local bool t_draws = false;

// Puts what a swap says in the log, also after so many calls that others are kept out of it.
struct Unhushed {
  bool was = ik_hush(false);
  ~Unhushed() { ik_hush(was); }
};

int32_t swap_end(const std::string& state) {
  const Unhushed loud;
  const size_t at = swap_id_at(state, g_swap);
  if (at == std::string::npos) {
    ik_log("  display: no swap id 0x%x in a state of %zu bytes\n", g_swap, state.size());
    return kIOReturnBadArgument;
  }
  uint32_t layers[4];
  memcpy(layers, state.data() + at + 4, sizeof layers);
  uint32_t shown = 0;
  for (uint32_t id : layers)
    if (id && !shown) shown = id;
  if (g_frames < 20 && state.size() >= 56) {
    // The times it names, the one it wants to be seen at first: how far off they are, in ms.
    static const double tick = [] {
      mach_timebase_info_data_t base;
      mach_timebase_info(&base);
      return static_cast<double>(base.numer) / base.denom / 1e6;
    }();
    const auto now = static_cast<double>(mach_continuous_time());
    std::string times;
    for (size_t i = 0; i < 7; ++i) {
      uint64_t stamp;
      memcpy(&stamp, state.data() + 8 * i, sizeof stamp);
      char one[32];
      snprintf(one, sizeof one, " %.1f", (static_cast<double>(stamp) - now) * tick);
      times += stamp ? one : " -";
    }
    ik_log("  display: swap %u of surface 0x%x, times%s\n", g_swap - kFirstSwap, shown, times.c_str());
  }
  if (++g_frames <= 3)
    ik_log("  display: swap %u, id at 0x%zx of 0x%zx, layers 0x%x 0x%x 0x%x 0x%x\n", g_swap - kFirstSwap, at,
           state.size(), layers[0], layers[1], layers[2], layers[3]);
  ik_swap swap = {};
  swap.number = g_swap - kFirstSwap;
  swap.surface = shown;
  // Slots for events (iDroid's layout): the values to wait for and to signal, then both events' ports.
  if ((at == 0x98 || at == 0xd8) && state.size() >= at + 0x238)
    for (size_t slot = 0; slot < 4; ++slot) {  // one a layer; the fifth holds something else in iOS 26.2
      ik_swap_event wait = {}, signal = {};
      memcpy(&wait.port, state.data() + at + 0x210 + 4 * slot, 4);
      memcpy(&signal.port, state.data() + at + 0x224 + 4 * slot, 4);
      memcpy(&wait.value, state.data() + 0x50 + 8 * slot, 8);
      memcpy(&signal.value, state.data() + 0x78 + 8 * slot, 8);
      if (wait.port) swap.waits[swap.wait_count++] = wait;
      if (signal.port) swap.signals[swap.signal_count++] = signal;
    }
  if (g_frames <= 3) {
    for (int i = 0; i < swap.wait_count; ++i)
      ik_log("  display: drawn once 0x%x is at %llu\n", swap.waits[i].port, static_cast<unsigned long long>(swap.waits[i].value));
    for (int i = 0; i < swap.signal_count; ++i)
      ik_log("  display: 0x%x gets %llu once it is off\n", swap.signals[i].port, static_cast<unsigned long long>(swap.signals[i].value));
    std::string words;
    for (size_t o = 0; o + 4 <= state.size() && words.size() < 900; o += 4) {
      uint32_t word;
      memcpy(&word, state.data() + o, 4);
      char text[24];
      snprintf(text, sizeof text, " %zx:%x", o, word);
      if (word) words += text;
    }
    ik_log("  display: its state:%s\n", words.c_str());
  }
  if (g_panel.swap) g_panel.swap(&swap);
  else if (shown && g_panel.show) g_panel.show(shown);
  return 0;
}

// A call of IOMobileFramebuffer's client. The numbers are those of iOS 27.2.1. What is not
// known here succeeds with zeros. `numbers` and `bytes` have the size the caller has room for.
int32_t display_call(uint32_t selector, const std::vector<uint64_t>& scalars, const std::string& in,
                     std::vector<uint64_t>& numbers, std::vector<uint8_t>& bytes) {
  const uint32_t ppi = g_panel.ppi ? g_panel.ppi : 460;
  switch (selector) {
    case 4:  // SwapBegin: the swap's id
      t_draws = true;
      ++g_swap;
      if (!numbers.empty()) numbers[0] = g_swap;
      return 0;
    case 5:  // SwapEnd: from the thread that paints, which is another one
      t_draws = true;
      return swap_end(in);
    case 8:  // GetDisplaySize
      if (numbers.size() < 2) return kIOReturnBadArgument;
      numbers[0] = g_panel.width;
      numbers[1] = g_panel.height;
      return 0;
    case 12:  // RequestPowerChange(on)
      if (!scalars.empty()) g_panel_on = scalars[0] != 0;
      return 0;
    case 18:  // IsMainDisplay
      if (!numbers.empty()) numbers[0] = 1;
      return 0;
    case 25:  // GetPowerState
      if (!numbers.empty()) numbers[0] = g_panel_on;
      return 0;
    case 28:  // GetDotPitch
      if (!numbers.empty()) numbers[0] = ppi;
      return 0;
    case 29: {  // GetDisplayArea: inches, {height, width}
      if (bytes.size() < 8) return kIOReturnBadArgument;
      const float area[2] = {static_cast<float>(g_panel.height) / static_cast<float>(ppi),
                             static_cast<float>(g_panel.width) / static_cast<float>(ppi)};
      memcpy(bytes.data(), area, sizeof area);
      return 0;
    }
    case 74:  // frame info by name: there is none, so the compositor keeps its own time
      return !scalars.empty() && scalars[0] ? kIOReturnBadArgument : 0;
    default:
      return 0;
  }
}

// The display's backlight. backboardd's CoreBrightness finds the phone's own, but iOS does not
// let an app read how bright it goes, and without that CoreBrightness has no display to set the
// brightness of. So it gets this one instead. The range is the iPhone 12 Pro Max's; what is set
// is accepted and changes nothing, least of all the phone's own brightness.
// (That a service with `backlight-control` is all it takes was found out by iDroid,
// tools/fwprep/registry.go, backlightService.)
Node make_backlight() {
  constexpr uint32_t kLeast = 4, kMiddle = 155, kMost = 1200, kUserMost = 850, kDimmed = 2;  // nits
  const auto fixed = [](double nits) { return static_cast<uint32_t>(nits * 65536); };        // 16.16
  const auto bytes = [](uint32_t v) { return std::string(reinterpret_cast<const char*>(&v), 4); };
  const auto level = [](uint32_t least, uint32_t most, uint32_t now) {
    return dictionary({{"min", number(least, 32)}, {"max", number(most, 32)}, {"value", number(now, 32)}});
  };
  // How bright each hundredth of the slider is: each step brighter than the last by the same part.
  std::string steps;
  for (int i = 0; i <= 100; ++i) steps += bytes(fixed(kLeast * std::pow(double{kMost} / kLeast, i / 100.0)));

  Node light;
  light.name = "backlight";
  light.cls = "AppleARMBacklight";
  light.chain = {"AppleARMBacklight", "IOService", "IORegistryEntry", "OSObject"};
  light.own = 1;
  light.id = 0x1FFFF0002;
  light.props = dictionary(
      {{"IOClass", text("AppleARMBacklight")},
       {"IOProviderClass", text("IOPlatformDevice")},
       {"backlight-control", boolean(true)},
       {"new-backlight-architecture", boolean(true)},
       {"IODisplayParameters", dictionary({{"brightness", level(0, 65536, 32768)},
                                           {"rawBrightness", level(0, 2047, 1023)},
                                           {"BrightnessMilliNits", level(kLeast * 1000, kMost * 1000, kMiddle * 1000)},
                                           {"BrightnessMicroAmps", level(0, 0, 0)}})},
       {"backlight-calibration-parameters", dictionary({{"lMinProduct", number(fixed(kLeast), 32)},
                                                        {"lMidProduct", number(fixed(kMiddle), 32)},
                                                        {"lMaxProduct", number(fixed(kMost), 32)},
                                                        {"lMinPanel", number(fixed(kLeast), 32)},
                                                        {"lMidPanel", number(fixed(kMiddle), 32)},
                                                        {"lMaxPanel", number(fixed(kMost), 32)},
                                                        {"current-for-mid-backlight", number(0, 32)},
                                                        {"current-for-max-backlight", number(0, 32)},
                                                        {"hardware-max-current-limit", number(25 << 16, 32)},
                                                        {"milliAmps2NitsScaleFactor", number(0, 32)}})},
       {"backlight-marketing-table", data(steps)},
       {"user-accessible-max-nits", data(bytes(fixed(kUserMost)))},
       {"digital-dimming-min-nits", data(bytes(fixed(kDimmed)))}});
  return light;
}

// A file of this name in Brew's folder leaves the backlight to iOS, to compare.
bool backlight_wanted() {
  const char* home = getenv("HOME");
  return !home || access((std::string(home) + "/Documents/no-backlight").c_str(), F_OK) != 0;
}

std::vector<Node> make_nodes() {
  Node display;
  display.name = "disp0";
  display.cls = "IOMobileFramebufferShim";
  display.chain = {"IOMobileFramebufferShim", "IOMobileFramebuffer", "IOService", "IORegistryEntry", "OSObject"};
  display.own = 2;
  display.id = 0x1FFFF0001;  // far from iOS's own, which count up from 0x100000000
  // One plane that takes the whole frame: a swap shows one surface here.
  display.props = dictionary({{"IOClass", text("IOMobileFramebufferShim")},
                              {"IOProviderClass", text("AppleARMIODevice")},
                              {"IOUserClientClass", text("IOMobileFramebufferUserClient")},
                              {"IOMFBDisplayExternal", boolean(false)},
                              {"IOMFBNumLayers", dictionary({{"MaxNumLayers", number(1, 32)},
                                                             {"FullFrameRequired", boolean(true)}})}});
  std::vector<Node> nodes = {std::move(display)};
  const bool light = backlight_wanted();
  if (light) nodes.push_back(make_backlight());
  ik_log("the display's backlight is %s\n", light ? "Brew's" : "left to iOS");
  return nodes;
}

// ---- answering ----

// A search sent to the main port. False: it is not for a service of ours.
bool search(const Request& rq, Reply& out) {
  Reader rd(rq);
  const bool notification = rq.id == 2849 || rq.id == 2868 || rq.id == 2883 || rq.id == 2884;
  std::string type = notification ? rd.cstr() : std::string();
  bool binary, first = false;
  switch (rq.id) {
    case 2873: first = true; [[fallthrough]];  // get_matching_service, _services
    case 2804: case 2849: case 2868: binary = false; break;
    case 2880: first = true; [[fallthrough]];
    case 2881: case 2883: case 2884: binary = true; break;
    default: return false;
  }
  Value m;
  if (!parse_matching(binary ? rd.inband() : rd.cstr(), &m)) return false;
  if (!is_ours(m)) {  // iOS answers; each question is worth one line
    static std::set<std::string> asked;
    if (asked.size() < 200 && asked.insert(describe(m)).second) ik_log("  IOKit: iOS is asked for %s\n", describe(m).c_str());
    return false;
  }
  std::vector<size_t> found;
  if (type != "IOServiceTerminate") found = match_all(m);
  ik_log("  IOKit: %s%s: %zu of ours\n", notification ? "news of " : "", describe(m).c_str(), found.size());
  // Ours neither come nor go, so what is there now is all the news there will be.
  if (first) out.ports.push_back(found.empty() ? 0 : node_port(found[0]));
  else out.ports.push_back(iterator_port(std::move(found)));
  return true;
}

// A call of the power manager's client. Brew's guests have no say in the phone's sleep.
int32_t power_call(uint32_t selector, const std::vector<uint64_t>&, const std::string&, std::vector<uint64_t>& numbers,
                   std::vector<uint8_t>&) {
  // kPMRequestIdleSleepRevert: 1 says it is awake. After 0 powerd waits for the next wake.
  if (selector == 17 && !numbers.empty()) numbers[0] = 1;
  return 0;
}

using Client = int32_t (*)(uint32_t, const std::vector<uint64_t>&, const std::string&, std::vector<uint64_t>&,
                           std::vector<uint8_t>&);

void method(const std::string& name, Client client, const Request& rq, Reply& out) {
  Reader rd(rq);
  if (rq.id == 2866) {  // asynchronous: nothing here completes later, so the references go unused
    const uint32_t references = rd.u32();
    for (uint32_t i = 0; i < references && i < 8; ++i) rd.u64();
  }
  const uint32_t selector = rd.u32(), count = rd.u32();
  if (count > 16) { out.ret = kIOReturnBadArgument; return; }
  std::vector<uint64_t> scalars(count);
  for (uint64_t& s : scalars) s = rd.u64();
  std::string in = rd.inband();
  const uint64_t far_in = rd.u64(), far_in_size = rd.u64();
  const uint32_t bytes_wanted = std::min(rd.u32(), 4096u), numbers_wanted = std::min(rd.u32(), 16u);
  if (far_in_size) {
    if (far_in_size > (1u << 20)) { out.ret = kIOReturnBadArgument; return; }
    in.resize(far_in_size);
    if (!ik_copy_in(in.data(), far_in, far_in_size)) { out.ret = kIOReturnBadArgument; return; }
  }
  std::vector<uint64_t> numbers(numbers_wanted);
  std::vector<uint8_t> bytes(bytes_wanted);
  if (client != display_call || selector < 4 || selector > 6 || g_frames < 3) {
    std::string values;
    char one[24];
    for (uint64_t s : scalars) {
      snprintf(one, sizeof one, " 0x%llx", static_cast<unsigned long long>(s));
      values += one;
    }
    for (size_t i = 0; i + 4 <= in.size() && i < 16; i += 4) {
      uint32_t word;
      memcpy(&word, in.data() + i, 4);
      snprintf(one, sizeof one, "%s%x", i ? " " : "; ", word);
      values += one;
    }
    ik_log("  %s call %u (in %zu numbers, %zu bytes, out %u, %u)%s%s\n", name.c_str(), selector, scalars.size(),
           in.size(), numbers_wanted, bytes_wanted, values.empty() ? "" : ":", values.c_str());
  }
  out.ret = client(selector, scalars, in, numbers, bytes);
  if (out.ret) return;
  out.inband(bytes.data(), bytes.size());
  out.u32(numbers_wanted);
  out.append(numbers.data(), 8 * numbers.size());
  out.u64(0);  // bytes written to memory the caller named
}

// A property's bytes in the form the request wants them, as memory.
void give_property(const Value& v, bool as_xml, Reader& rd, bool into_buffer, Reply& out) {
  std::vector<uint8_t> bytes;
  if (as_xml) {
    std::string x;
    xml(x, v);
    bytes.assign(x.begin(), x.end());
    bytes.push_back(0);
  } else {
    bytes = serialize(v);
  }
  const uint64_t size = bytes.size();
  if (into_buffer) {
    const uint64_t buffer = rd.u64(), room = rd.u64();
    if (buffer && room >= size) {
      if (!ik_copy_out(buffer, bytes.data(), bytes.size())) { out.ret = kIOReturnBadArgument; return; }
      out.ool({});
      out.u64(size);
      out.u32(0);
      return;
    }
    out.u64(0);
  }
  out.ool(std::move(bytes));
  out.u32(static_cast<uint32_t>(size));
}

// io_service_add_interest_notification(_64)(type, wake port, references), sent to the power
// manager. False: it is about something else than sleep, and for iOS.
bool sign_up(Request& rq, uint32_t service, Reply& out) {
  Reader rd(rq);
  const std::string type = rd.cstr();
  if ((type != "IOAppPowerStateInterest" && type != "IOPriorityPowerStateInterest") || rq.nports != 1 || !rq.ports[0])
    return false;
  Object o{Kind::kNotifier};
  const uint32_t count = rd.u32();
  for (uint32_t i = 0; i < count && i < 8; ++i) o.refs[i] = rq.id == 2869 ? rd.u64() : rd.u32();
  // A right of our own to send there, however the guest offered it.
  o.wake = rq.ports[0];
  if (rq.kinds[0] == MACH_MSG_TYPE_MOVE_SEND) rq.kinds[0] = 0;
  else if (rq.kinds[0] == MACH_MSG_TYPE_MAKE_SEND) mach_port_insert_right(mach_task_self(), o.wake, o.wake, MACH_MSG_TYPE_MAKE_SEND);
  else mach_port_mod_refs(mach_task_self(), o.wake, MACH_PORT_RIGHT_SEND, 1);
  if (mach_port_mod_refs(mach_task_self(), service, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS) o.service = service;
  ik_log("  IOKit: news of the phone's power will come from Brew\n");
  out.ports.push_back(add_object(std::move(o)));
  return true;
}

void stand_in(const Object& object, const Request& rq, Reply& out) {
  if (object.kind == Kind::kNotifier) {
    if (rq.id == 2800) out.cstr("IOServiceMessageUserNotification");
    else out.ret = kIOReturnUnsupported;
    return;
  }
  switch (rq.id) {
    case 2800: out.cstr("IOUserClient"); return;            // io_object_get_class
    case 2816: case 2818: case 2867: case 2864: return;     // close, set_notification_port(_64), unmap_memory
    case 2821: out.u32(0); return;                          // io_connect_set_properties
    case 2865: case 2866: return method(object.cls, power_call, rq, out);
    default:
      ik_log("  IOKit: request %u of a stand-in for %s is not known\n", rq.id, object.cls.c_str());
      out.ret = kIOReturnUnsupported;
  }
}

void serve(uint32_t port, Object& object, const Request& rq, Reply& out) {
  if (object.kind == Kind::kStandIn || object.kind == Kind::kNotifier) return stand_in(object, rq, out);
  Reader rd(rq);
  const Node& n = g_nodes[object.node];
  const bool node = object.kind == Kind::kNode, connection = object.kind == Kind::kConnection;
  const auto refuse = [&](int32_t why) { out.ret = why; };
  switch (rq.id) {
    case 2800:  // io_object_get_class
      out.cstr(node ? n.cls : connection ? "IOUserClient" : "IOUserIterator");
      return;
    case 2801:  // io_object_conforms_to
      out.u32(node && conforms(n, rd.cstr()));
      return;
    case 2802:  // io_iterator_next
      if (object.kind != Kind::kIterator) return refuse(kIOReturnBadArgument);
      out.ports.push_back(object.next < object.items.size() ? node_port(object.items[object.next++]) : 0);
      return;
    case 2803:  // io_iterator_reset
      object.next = 0;
      return;
    case 2834:  // io_iterator_is_valid
      out.u32(1);
      return;
    case 2816:  // io_service_close
    case 2864:  // io_connect_unmap_memory_from_task
    case 2832: case 2890:  // io_service_wait_quiet(_with_options)
    case 2851:  // io_service_acknowledge_notification
      return;
    case 2818: case 2867: {  // io_connect_set_notification_port(_64): nothing is ever sent there
      return;
    }
    case 2821:  // io_connect_set_properties
      out.u32(0);
      return;
    case 2863: case 2872:  // io_connect_map_memory_into_task, _method_var_output
      return refuse(kIOReturnUnsupported);
    case 2820:  // io_connect_add_client
      return refuse(kIOReturnBadArgument);
    case 2817:  // io_connect_get_service
      if (!connection) return refuse(kIOReturnBadArgument);
      out.ports.push_back(node_port(object.node));
      return;
    case 2865: case 2866:  // io_connect_method, _async_method
      if (!connection) return refuse(kIOReturnBadArgument);
      return method(n.name, display_call, rq, out);
    default:
      break;
  }
  if (!node) {
    ik_log("  IOKit: request %u of port 0x%x is not known\n", rq.id, port);
    return refuse(MIG_BAD_ID);
  }
  switch (rq.id) {
    case 2844: case 2882: {  // io_service_match_property_table(_bin): does this entry match?
      Value m;
      if (!parse_matching(rq.id == 2844 ? rd.cstr() : rd.inband(), &m)) return refuse(kIOReturnBadArgument);
      out.u32(matches(n, m));
      return;
    }
    case 2850: case 2869:  // io_service_add_interest_notification(_64): the notifier is only an object
    case 2813: case 2814: case 2833:  // children, parents, both: iOS's registry has no place for ours
      out.ports.push_back(iterator_port({}));
      return;
    case 2810: case 2843:  // io_registry_entry_get_name(_in_plane)
      out.cstr(n.name);
      return;
    case 2854:  // io_registry_entry_get_location_in_plane
      return refuse(kIOReturnNotFound);
    case 2826:  // io_registry_entry_get_path
      out.cstr(rd.cstr() + ":/" + n.name);
      return;
    case 2829:  // io_registry_entry_in_plane
      out.u32(rd.cstr() == "IOService");
      return;
    case 2871:  // io_registry_entry_get_registry_entry_id
      out.u64(n.id);
      return;
    case 2831:  // io_service_get_busy_state
      out.u32(0);
      return;
    case 2856:  // io_service_get_state: state, busy state, time spent busy
      out.u64(0);
      out.u32(0);
      out.u64(0);
      return;
    case 2828:  // io_registry_entry_set_properties
      out.u32(0);
      return;
    case 2812: {  // io_registry_entry_get_property_bytes(name, room)
      const std::string name = rd.cstr();
      const uint32_t room = rd.u32();
      const Value* v = n.props.get(name.c_str());
      std::string bytes;
      ik_log("  IOKit property %s of %s: %s\n", name.c_str(), n.name.c_str(), v ? "found" : "not found");
      if (!v) return refuse(kIOReturnNoResources);
      if (!prop_bytes(*v, &bytes)) return refuse(kIOReturnBadArgument);
      if (bytes.size() > room) return refuse(kIOReturnIPCError);
      out.inband(bytes.data(), bytes.size());
      return;
    }
    case 2805: case 2855: case 2879: case 2889: {
      // get_property (XML, by name), _recursively (XML), _bin(plane, name, options), _bin_buf
      if (rq.id != 2805) rd.cstr();
      const std::string name = rd.cstr();
      if (rq.id != 2805) rd.u32();
      const Value* v = n.props.get(name.c_str());
      ik_log("  IOKit property %s of %s: %s\n", name.c_str(), n.name.c_str(), v ? "found" : "not found");
      if (!v) return refuse(kIOReturnNotFound);
      return give_property(*v, rq.id == 2805 || rq.id == 2855, rd, rq.id == 2889, out);
    }
    case 2811: case 2878: case 2888:  // io_registry_entry_get_properties (XML), _bin, _bin_buf
      return give_property(n.props, rq.id == 2811, rd, rq.id == 2888, out);
    case 2862: {  // io_service_open_extended(task, type)
      if (!conforms(n, "IOMobileFramebuffer")) return refuse(kIOReturnUnsupported);  // there is nothing to call
      Object o{Kind::kConnection};
      o.node = object.node;
      ik_log("  IOKit: %s is opened, type %u\n", n.name.c_str(), rd.u32());
      const uint32_t opened = add_object(std::move(o));
      if (!opened) return refuse(kIOReturnNoResources);
      out.ports.push_back(opened);
      out.u32(0);  // result
      return;
    }
    default:
      ik_log("  IOKit: request %u of %s is not known\n", rq.id, n.name.c_str());
      return refuse(MIG_BAD_ID);
  }
}

// Found when Brew starts: later there may be a guest on the thread.
using ClassOf = kern_return_t (*)(mach_port_t, char*);
const ClassOf g_class_of = [] {
  void* kit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
  return reinterpret_cast<ClassOf>(kit ? dlsym(kit, "IOObjectGetClass") : nullptr);
}();

// Only for a service of iOS's: one of ours would have to answer the question itself.
std::string class_of(uint32_t service) {
  char cls[128] = "?";  // io_name_t
  if (g_class_of && service) g_class_of(service, cls);
  return cls;
}

uint32_t find_main_port() {
  void* kit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
  void* get = kit ? dlsym(kit, "IOMainPort") : nullptr;
  if (kit && !get) get = dlsym(kit, "IOMasterPort");  // its name before iOS 15
  mach_port_t port = MACH_PORT_NULL;
  if (get) reinterpret_cast<kern_return_t (*)(mach_port_t, mach_port_t*)>(get)(MACH_PORT_NULL, &port);
  return port;
}

}  // namespace

void ik_set_panel(const ik_panel* panel) {
  std::lock_guard<std::mutex> hold(g_lock);
  if (!g_main_port) g_main_port = find_main_port();
  g_panel = panel ? *panel : ik_panel{};
  g_panel_on = true;
  g_frames = 0;
  // The ports of an earlier panel stay: a guest that has one may still ask.
  if (panel && g_nodes.empty()) g_nodes = make_nodes();
}

bool ik_draws_here(void) { return t_draws; }

void ik_iokit_class(uint32_t port, char* name, size_t room) {
  std::unique_lock<std::mutex> hold(g_lock);
  const bool ours = g_objects.count(port) != 0;
  hold.unlock();
  strlcpy(name, ours ? "ours" : class_of(port).c_str(), room);
}

int ik_panel_frames(void) {
  std::lock_guard<std::mutex> hold(g_lock);
  return g_frames;
}

int ik_panel_show(uint32_t surface) {
  std::lock_guard<std::mutex> hold(g_lock);
  if (!g_panel.show) return -1;
  if (surface) g_panel.show(surface);
  return g_frames;
}

bool ik_iokit_message(const ik_iokit_request* message, uint64_t* result) {
  if (message->id < 2800 || message->id > 2899) return false;
  std::unique_lock<std::mutex> hold(g_lock);
  bool power = false;
  if ((message->id == 2850 || message->id == 2869) && !g_objects.count(message->to)) {
    hold.unlock();
    power = class_of(message->to) == "IOPMrootDomain";
    hold.lock();
  }
  const auto it = g_objects.find(message->to);
  const bool ours = it != g_objects.end();
  // The display's framework also asks what is above our display, which is nothing.
  const bool nothing = !ours && !message->to && g_panel.width && (message->id == 2879 || message->id == 2889);
  if (!ours && !nothing && !power && (!g_panel.width || !g_main_port || message->to != g_main_port)) return false;

  std::vector<uint8_t> bytes;
  Request rq;
  rq.id = message->id;
  Reply out;
  bool readable = message->size >= sizeof(mach_msg_header_t) && message->size <= (1u << 16);
  if (readable) {
    bytes.resize(message->size);
    readable = ik_copy_in(bytes.data(), message->from, bytes.size()) && parse(bytes, rq);
  }
  if (nothing) {
    if (readable) {
      Reader rd(rq);
      rd.cstr();
      ik_log("  IOKit property %s of nothing\n", rd.cstr().c_str());
    }
    return false;
  }
  if (ours) {
    if (readable) serve(it->first, it->second, rq, out);
    else out.ret = MIG_BAD_ARGUMENTS;
  } else if (!readable || !(power ? sign_up(rq, message->to, out) : search(rq, out))) {
    return false;
  }
  for (uint32_t i = 0; i < rq.nports; ++i)  // rights that were ours to keep
    if (rq.ports[i] && (rq.kinds[i] == MACH_MSG_TYPE_MOVE_SEND || rq.kinds[i] == MACH_MSG_TYPE_MOVE_SEND_ONCE))
      mach_port_deallocate(mach_task_self(), rq.ports[i]);

  *result = MACH_MSG_SUCCESS;
  if (!message->into) return true;
  const std::vector<uint8_t> reply = out.message(rq.id, message->reply);
  if (reply.size() > message->room) *result = MACH_RCV_TOO_LARGE;
  else if (!ik_copy_out(message->into, reply.data(), reply.size())) *result = MACH_RCV_INVALID_DATA;
  return true;
}

bool ik_iokit_refused(const ik_iokit_request* message) {
  const std::string cls = class_of(message->to);
  const bool ours = cls == "IOPMrootDomain";
  ik_log("  IOKit: iOS does not open %s for an app%s\n", cls.c_str(), ours ? ", Brew stands in" : "");
  if (!ours) return false;
  std::lock_guard<std::mutex> hold(g_lock);
  Object o{Kind::kStandIn};
  o.cls = cls;
  Reply out;
  out.ports.push_back(add_object(std::move(o)));
  out.u32(0);  // result
  const std::vector<uint8_t> reply = out.message(message->id, message->reply);
  return out.ports[0] && reply.size() <= message->room && ik_copy_out(message->into, reply.data(), reply.size());
}

int ik_power_news(uint32_t what) {
#pragma pack(push, 4)
  struct {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t service;
    uint32_t size, type;  // OSNotificationHeader64
    uint64_t refs[8];
    uint32_t what;        // IOServiceInterestContent64
    uint64_t argument;
  } news;
#pragma pack(pop)
  static uint64_t serial = 0;
  int told = 0;
  std::lock_guard<std::mutex> hold(g_lock);
  for (const auto& [port, object] : g_objects) {
    if (object.kind != Kind::kNotifier || !is_held(port)) continue;
    memset(&news, 0, sizeof news);
    news.head.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    news.head.msgh_size = sizeof news;
    news.head.msgh_remote_port = object.wake;
    news.head.msgh_id = 53;  // kOSNotificationMessageID
    news.body.msgh_descriptor_count = 1;
    news.service.name = object.service;
    news.service.disposition = MACH_MSG_TYPE_COPY_SEND;
    news.service.type = MACH_MSG_PORT_DESCRIPTOR;
    news.size = 12;   // of what follows the references
    news.type = 160;  // kIOServiceMessageNotificationType
    memcpy(news.refs, object.refs, sizeof news.refs);
    news.what = what;
    news.argument = ++serial;  // the guest names it when it agrees
    told += mach_msg(&news.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof news, 0, MACH_PORT_NULL, 100, MACH_PORT_NULL) ==
            MACH_MSG_SUCCESS;
  }
  ik_log("power news 0x%x for %d programs\n", what, told);
  return told;
}

bool ik_iokit_trap(uint32_t connection, uint64_t* result) {
  std::lock_guard<std::mutex> hold(g_lock);
  if (!g_objects.count(connection)) return false;
  *result = static_cast<uint32_t>(kIOReturnUnsupported);
  return true;
}
