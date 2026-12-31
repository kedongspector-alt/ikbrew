// SPDX-License-Identifier: GPL-3.0-or-later
// Build-machine test of iokit.cpp on its own: requests as IOKitLib writes them, and a
// good many broken ones.
#include "iokit.cpp"

#include <cstdarg>
#include <random>

static bool g_loud = true;
void ik_log(const char* format, ...) {
  if (!g_loud) return;
  va_list args;
  va_start(args, format);
  vprintf(format, args);
  va_end(args);
}
bool ik_hush(bool) { return false; }
bool ik_copy_in(void* to, uint64_t from, size_t size) {
  vm_size_t got = 0;
  return vm_read_overwrite(mach_task_self(), from, size, reinterpret_cast<vm_address_t>(to), &got) == KERN_SUCCESS;
}
bool ik_copy_out(uint64_t to, const void* from, size_t size) {
  return vm_write(mach_task_self(), to, reinterpret_cast<vm_offset_t>(from),
                  static_cast<mach_msg_type_number_t>(size)) == KERN_SUCCESS;
}

static int g_failed = 0;
#define CHECK(what) do { if (!(what)) { printf("FAILED line %d: %s\n", __LINE__, #what); ++g_failed; } } while (0)

static uint32_t g_shown = 0;
static int g_shows = 0;
static void show(uint32_t surface) { g_shown = surface; ++g_shows; }

struct Data {  // a request's data
  std::vector<uint8_t> b;
  Data& raw(const void* p, size_t n) {
    const auto* from = static_cast<const uint8_t*>(p);
    if (n) b.insert(b.end(), from, from + n);
    while (b.size() & 3) b.push_back(0);
    return *this;
  }
  Data& u32(uint32_t v) { return raw(&v, 4); }
  Data& u64(uint64_t v) { return raw(&v, 8); }
  Data& bytes(const std::string& s) { return u32(static_cast<uint32_t>(s.size())).raw(s.data(), s.size()); }
  Data& cstr(const std::string& s) { return u32(0).bytes(s + '\0'); }
};

struct Answer {
  bool ours = false;
  uint64_t result = 0;
  int32_t ret = 0;
  std::vector<uint32_t> ports;
  std::string memory;  // of a memory descriptor
  std::vector<uint8_t> data;
  uint32_t u32(size_t at) const { uint32_t v = 0; if (at + 4 <= data.size()) memcpy(&v, data.data() + at, 4); return v; }
  uint64_t u64(size_t at) const { uint64_t v = 0; if (at + 8 <= data.size()) memcpy(&v, data.data() + at, 8); return v; }
};

static Answer ask_raw(uint32_t to, uint32_t id, std::vector<uint8_t> request, uint32_t room = 8192) {
  std::vector<uint8_t> into(room + 4);
  ik_iokit_request m = {reinterpret_cast<uint64_t>(request.data()), reinterpret_cast<uint64_t>(into.data()),
                  static_cast<uint32_t>(request.size()), room, to, 0x1234, id};
  Answer a;
  a.ours = ik_iokit_message(&m, &a.result);
  if (!a.ours || a.result) return a;
  mach_msg_header_t head;
  memcpy(&head, into.data(), sizeof head);
  CHECK(head.msgh_id == static_cast<int>(id + 100) && head.msgh_size <= room && head.msgh_local_port == 0x1234);
  size_t at = sizeof head;
  if (head.msgh_bits & MACH_MSGH_BITS_COMPLEX) {
    uint32_t count;
    memcpy(&count, &into[at], 4);
    at += 4;
    for (uint32_t i = 0; i < count; ++i) {
      if (into[at + 11] == MACH_MSG_PORT_DESCRIPTOR) {
        uint32_t name;
        memcpy(&name, &into[at], 4);
        a.ports.push_back(name);
        at += 12;
      } else {
        uint64_t address;
        uint32_t size;
        memcpy(&address, &into[at], 8);
        memcpy(&size, &into[at + 12], 4);
        if (size) {
          a.memory.assign(reinterpret_cast<const char*>(address), size);
          vm_deallocate(mach_task_self(), address, size);
        }
        at += 16;
      }
    }
    at += 8;
  } else {
    memcpy(&a.ret, &into[at + 8], 4);
    at += 12;
  }
  if (at < head.msgh_size) a.data.assign(into.begin() + static_cast<long>(at), into.begin() + head.msgh_size);
  return a;
}

static Answer ask(uint32_t to, uint32_t id, const Data& data = {}, const std::vector<uint32_t>& ports = {}) {
  Data m;
  m.b.resize(sizeof(mach_msg_header_t));
  if (!ports.empty()) {
    m.b[3] = 0x80;  // MACH_MSGH_BITS_COMPLEX
    m.u32(static_cast<uint32_t>(ports.size()));
    for (uint32_t p : ports) m.u32(p).u32(0).u32(MACH_MSG_TYPE_COPY_SEND << 16);
  }
  if (!data.b.empty()) m.u64(0x100000000).raw(data.b.data(), data.b.size());
  return ask_raw(to, id, m.b);
}

static Answer call(uint32_t connection, uint32_t selector, const std::vector<uint64_t>& numbers, const std::string& bytes,
                   uint32_t numbers_out, uint32_t bytes_out) {
  Data d;
  d.u32(selector).u32(static_cast<uint32_t>(numbers.size()));
  for (uint64_t n : numbers) d.u64(n);
  d.bytes(bytes).u64(0).u64(0).u32(bytes_out).u32(numbers_out).u64(0).u64(0);
  return ask(connection, 2865, d);
}

static std::string xml_for(const char* cls) {
  return std::string("<dict><key>IOProviderClass</key><string>") + cls + "</string></dict>";
}

int main() {
  const uint32_t main_port = find_main_port();
  CHECK(main_port != 0);
  CHECK(!ask(main_port, 2873, Data().cstr(xml_for("IOMobileFramebuffer"))).ours);  // no display yet

  ik_panel panel = {390, 844, 153, show};
  ik_set_panel(&panel);
  Answer a = ask(main_port, 2873, Data().cstr(xml_for("IOMobileFramebuffer")));
  CHECK(a.ours && a.ports.size() == 1 && a.ports[0]);
  const uint32_t display = a.ports.empty() ? 0 : a.ports[0];

  // The same in binary, as newer versions ask.
  std::vector<uint8_t> binary = serialize(dictionary({{"IOProviderClass", text("IOMobileFramebufferShim")}}));
  a = ask(main_port, 2880, Data().bytes(std::string(binary.begin(), binary.end())));
  CHECK(a.ours && a.ports.size() == 1 && a.ports[0] == display);

  // The rest is iOS's.
  for (const char* cls : {"IOService", "AGXAccelerator", "IOSurfaceRoot", "AppleKeyStore"})
    CHECK(!ask(main_port, 2873, Data().cstr(xml_for(cls))).ours);
  CHECK(!ask(main_port, 2809, Data().cstr("IOService:/")).ours);
  CHECK(!ask(mach_task_self(), 2873, Data().cstr(xml_for("IOMobileFramebuffer"))).ours);

  // An iterator, and news of what is there already.
  for (uint32_t id : {2804u, 2884u}) {
    Data d = id == 2804 ? Data().cstr(xml_for("IOMobileFramebuffer"))
                        : Data().cstr("IOServiceFirstMatch").bytes(std::string(binary.begin(), binary.end()));
    a = ask(main_port, id, d);
    CHECK(a.ours && a.ports.size() == 1 && a.ports[0]);
    const uint32_t all = a.ports.empty() ? 0 : a.ports[0];
    a = ask(all, 2802);
    CHECK(a.ports.size() == 1 && a.ports[0] == display);
    a = ask(all, 2802);
    CHECK(a.ports.size() == 1 && a.ports[0] == 0);
  }

  a = ask(display, 2800);
  CHECK(a.ret == 0 && a.data.size() > 8 && !strcmp(reinterpret_cast<const char*>(&a.data[8]), "IOMobileFramebufferShim"));
  CHECK(ask(display, 2801, Data().cstr("IOService")).u32(0) == 1);
  CHECK(ask(display, 2801, Data().cstr("IOHIDSystem")).u32(0) == 0);
  CHECK(ask(display, 2871).u64(0) == 0x1FFFF0001);

  Value v;
  a = ask(display, 2879, Data().cstr("IOService").cstr("IOMFBNumLayers").u32(0));
  CHECK(!a.memory.empty() && a.u32(0) == a.memory.size() && parse_matching(a.memory, &v) &&
        v.get("MaxNumLayers") && v.get("MaxNumLayers")->num == 1);
  CHECK(ask(display, 2879, Data().cstr("IOService").cstr("no such thing").u32(0)).ret == kIOReturnNotFound);
  std::vector<uint8_t> buffer(4096);
  a = ask(display, 2888, Data().u64(reinterpret_cast<uint64_t>(buffer.data())).u64(buffer.size()));
  v = {};
  CHECK(a.u64(0) > 0 && a.u64(0) <= buffer.size() &&
        parse_matching(std::string(buffer.begin(), buffer.begin() + static_cast<long>(a.u64(0))), &v) && v.dict.size() == 5);
  a = ask(display, 2811);
  v = {};
  CHECK(!a.memory.empty() && parse_matching(a.memory, &v) && v.get("IOMFBDisplayExternal") && !v.get("IOMFBDisplayExternal")->b);

  // The display's client.
  a = ask(display, 2862, Data().u32(0).u64(0x100000000).u32(0), {mach_task_self()});
  CHECK(a.ports.size() == 1 && a.ports[0] && a.u32(0) == 0);
  const uint32_t client = a.ports.empty() ? 0 : a.ports[0];
  a = call(client, 8, {}, "", 2, 0);
  CHECK(a.ret == 0 && a.u32(0) == 0 && a.u32(4) == 2 && a.u64(8) == 390 && a.u64(16) == 844 && a.data.size() == 32);
  a = call(client, 29, {}, "", 0, 8);
  CHECK(a.ret == 0 && a.u32(0) == 8);
  for (size_t place : {size_t{0x98}, size_t{0xd8}, size_t{0x120}}) {
    a = call(client, 4, {}, "", 1, 0);
    const auto id = static_cast<uint32_t>(a.u64(8));
    CHECK(id > kFirstSwap);
    std::string state(0x800, '\0');
    const uint32_t surface = 0x40 + static_cast<uint32_t>(place);
    memcpy(&state[place], &id, 4);
    memcpy(&state[place + 4], &surface, 4);
    const int before = g_shows;
    CHECK(call(client, 5, {}, state, 0, 0).ret == 0 && g_shown == surface && g_shows == before + 1);
    CHECK(call(client, 5, {}, std::string(0x800, '\0'), 0, 0).ret != 0 && g_shows == before + 1);
  }
  CHECK(ik_panel_frames() == 3);
  // A swap with events, to a panel that takes them.
  static ik_swap got;
  panel.swap = [](const ik_swap* swap) { got = *swap; };
  ik_set_panel(&panel);
  for (size_t shift : {size_t{0}, size_t{0x40}}) {
    a = call(client, 4, {}, "", 1, 0);
    const auto id = static_cast<uint32_t>(a.u64(8));
    std::string state(shift ? 0x830 : 0x560, '\0');
    const auto put = [&](size_t where, auto value) { memcpy(&state[where], &value, sizeof value); };
    put(0x98 + shift, id);
    put(0x9c + shift, uint32_t{0x77});
    put(0x50 + 8, uint64_t{0x100000005});
    put(0x78, uint64_t{9});
    put(0x2a8 + shift + 4, uint32_t{0x1203});
    put(0x2bc + shift, uint32_t{0x1303});
    const int before = g_shows;
    got = {};
    CHECK(call(client, 5, {}, state, 0, 0).ret == 0 && g_shows == before && got.surface == 0x77);
    CHECK(got.wait_count == 1 && got.waits[0].port == 0x1203 && got.waits[0].value == 0x100000005);
    CHECK(got.signal_count == 1 && got.signals[0].port == 0x1303 && got.signals[0].value == 9);
    CHECK(call(client, 5, {}, state.substr(0, 0xb0 + shift), 0, 0).ret == 0 && got.wait_count == 0 && got.signal_count == 0);
  }
  uint64_t result = 0;
  CHECK(ik_iokit_trap(client, &result) && result == 0xe00002c7);
  CHECK(!ik_iokit_trap(mach_task_self(), &result));

  // A service that iOS keeps from apps: the real one's class decides.
  void* kit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
  const auto matching = reinterpret_cast<const void* (*)(const char*)>(dlsym(kit, "IOServiceMatching"));
  const auto find = reinterpret_cast<uint32_t (*)(mach_port_t, const void*)>(dlsym(kit, "IOServiceGetMatchingService"));
  for (const char* cls : {"IOPMrootDomain", "IOResources"}) {
    const uint32_t service = find(0, matching(cls));
    CHECK(service != 0);
    std::vector<uint8_t> into(256);
    ik_iokit_request m = {0, reinterpret_cast<uint64_t>(into.data()), 0, 256, service, 0x1234, 2862};
    const bool played = ik_iokit_refused(&m);
    CHECK(played == !strcmp(cls, "IOPMrootDomain"));
    if (!played) continue;
    uint32_t words[7];
    memcpy(words, &into[sizeof(mach_msg_header_t)], sizeof words);
    CHECK(words[0] == 1 && words[1] != 0 && words[6] == 0);
    a = call(words[1], 17, {}, "", 1, 0);
    CHECK(a.ret == 0 && a.u64(8) == 1);
    CHECK(call(words[1], 3, {1}, "", 0, 0).ret == 0);
    CHECK(ask(words[1], 2816).ret == 0 && ask(words[1], 2826, Data().cstr("IOService")).ret != 0);
  }

  // Who signs up for news of the phone's sleep hears it from Brew.
  {
    const uint32_t service = find(0, matching("IOPMrootDomain"));
    mach_port_t wake = MACH_PORT_NULL;
    CHECK(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &wake) == KERN_SUCCESS &&
          mach_port_insert_right(mach_task_self(), wake, wake, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    Data d;
    d.cstr("IOAppPowerStateInterest").u32(8);
    for (uint64_t i = 0; i < 8; ++i) d.u64(0x1111111100000000 + i);
    a = ask(service, 2869, d, {wake});
    CHECK(a.ours && a.ports.size() == 1 && a.ports[0]);
    const uint32_t notifier = a.ports.empty() ? 0 : a.ports[0];
    CHECK(!ask(service, 2869, Data().cstr("IOGeneralInterest").u32(0), {wake}).ours);
    CHECK(ik_power_news(IK_POWER_SLEEP) == 1);
    uint8_t got[256] = {};
    auto* head = reinterpret_cast<mach_msg_header_t*>(got);
    CHECK(mach_msg(head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof got, wake, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    uint32_t words[2], what;
    uint64_t ref;
    memcpy(words, got + 40, 8);
    memcpy(&ref, got + 48 + 8 * 7, 8);
    memcpy(&what, got + 48 + 64, 4);
    CHECK(head->msgh_id == 53 && head->msgh_size == 124 && words[0] == 12 && words[1] == 160 && ref == 0x1111111100000007 &&
          what == IK_POWER_SLEEP);
    mach_msg_destroy(head);
    CHECK(mach_port_deallocate(mach_task_self(), notifier) == KERN_SUCCESS && ik_power_news(IK_POWER_AWAKE) == 0);
  }

  // The backlight, asked for as CoreBrightness does: by a property, without a class.
  {
    const std::string wanted = "<dict><key>IOPropertyMatch</key><dict><key>backlight-control</key><true/></dict></dict>";
    a = ask(main_port, 2804, Data().cstr(wanted));
    CHECK(a.ours && a.ports.size() == 1 && a.ports[0]);
    a = ask(a.ports.empty() ? 0 : a.ports[0], 2802);
    CHECK(a.ours && a.ports.size() == 1 && a.ports[0] && a.ports[0] != display);
    const uint32_t light = a.ports.empty() ? 0 : a.ports[0];
    CHECK(ask(light, 2801, Data().cstr("AppleARMBacklight")).u32(0) == 1);
    CHECK(ask(light, 2801, Data().cstr("IOMobileFramebuffer")).u32(0) == 0);
    CHECK(ask(light, 2871).u64(0) == 0x1FFFF0002);
    const auto property = [&](const char* name) {
      Value got;
      const Answer found = ask(light, 2879, Data().cstr("IOService").cstr(name).u32(0));
      if (!found.ret) BinParser(reinterpret_cast<const uint8_t*>(found.memory.data()), found.memory.size()).parse(&got);
      return got;
    };
    const Value parameters = property("IODisplayParameters");
    const Value* brightness = parameters.get("brightness");
    CHECK(brightness && brightness->get("min") && brightness->get("max") && brightness->get("max")->num == 65536 &&
          brightness->get("value") && brightness->get("value")->num == 32768);
    const Value* nits = parameters.get("BrightnessMilliNits");
    CHECK(nits && nits->get("min")->num == 4000 && nits->get("max")->num == 1200000);
    CHECK(property("new-backlight-architecture").b);
    const Value range = property("backlight-calibration-parameters");
    CHECK(range.get("lMinPanel") && range.get("lMinPanel")->num == 4 << 16 && range.get("lMaxPanel")->num == 1200 << 16);
    const Value table = property("backlight-marketing-table");
    CHECK(table.t == Value::kData && table.s.size() == 404);
    uint32_t steps[101] = {};
    memcpy(steps, table.s.data(), std::min(table.s.size(), sizeof steps));
    CHECK(steps[0] == 4 << 16 && steps[100] >= (1200u << 16) - 1 && steps[100] <= 1200u << 16);
    for (int i = 1; i <= 100; ++i) CHECK(steps[i] > steps[i - 1]);
    CHECK(property("kUSBContainerID").t == Value::kNone);
    CHECK(ask(light, 2828).ours && !ask(light, 2828).ret);                    // to set something is fine
    CHECK(ask(light, 2862, Data().u32(0)).ret == kIOReturnUnsupported);       // it has no calls of its own
    CHECK(!ask(main_port, 2873, Data().cstr("<dict><key>IOPropertyMatch</key><dict><key>keyboard</key><true/></dict></dict>")).ours);
  }

  // Objects nobody holds any more are cleared away; the ones in use are not.
  g_loud = false;
  for (int i = 0; i < 2000; ++i) {
    a = ask(display, 2813, Data().cstr("IOService"));
    CHECK(a.ports.size() == 1 && mach_port_deallocate(mach_task_self(), a.ports[0]) == KERN_SUCCESS);
  }
  CHECK(g_objects.size() < 300 && g_objects.count(display) && g_objects.count(client));

  // Too little room for the answer, and requests cut short or full of nonsense.
  CHECK(ask_raw(display, 2800, std::vector<uint8_t>(24), 30).result == MACH_RCV_TOO_LARGE);
  std::mt19937 random(1);
  for (int i = 0; i < 60000; ++i) {
    std::vector<uint8_t> junk(random() % 200);
    for (uint8_t& b : junk) b = random() % 3 ? 0 : static_cast<uint8_t>(random());
    if (junk.size() > 16 && random() % 2) memset(junk.data(), 0, 16);  // more often not complex
    // Rights named in junk must not be real ones of this process.
    if (junk.size() > 3) junk[3] &= 0x7f;
    const uint32_t to[] = {display, client, main_port};
    a = ask_raw(to[random() % 3], 2800 + random() % 100, junk);
    for (uint32_t p : a.ports)
      if (p && p != display) mach_port_deallocate(mach_task_self(), p);
  }
  CHECK(!parse_matching("</>", &v) && !parse_matching("<dict></></dict>", &v));
  for (int i = 0; i < 20000; ++i) {  // and property lists with a byte or two wrong
    std::string s = i % 2 ? std::string(binary.begin(), binary.end()) : xml_for("IOMobileFramebuffer");
    for (int n = 0; n < 2; ++n) s[random() % s.size()] = static_cast<char>(random());
    s.resize(random() % (s.size() + 1));
    v = {};
    parse_matching(s, &v);
  }
  CHECK(g_objects.count(display) && g_objects.count(client));

  ik_set_panel(nullptr);
  CHECK(!ask(main_port, 2873, Data().cstr(xml_for("IOMobileFramebuffer"))).ours);
  puts(g_failed ? "iokit: FAILED" : "iokit: ok");
  return g_failed != 0;
}
