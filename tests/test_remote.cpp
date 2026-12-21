#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "app/binds.hpp"
#include "app/remote.hpp"
#include "app/settings.hpp"
#include "app/ui/builder.hpp"
#include "app/ui/menu.hpp"
#include "app/ui/osk.hpp"
#include "fakes/fake_fs.hpp"
#include "features/link/cheats.hpp"
#include "game/builds.hpp"
#include "game/env.hpp"
#include "platform/input.hpp"
#include "platform/memory.hpp"

using namespace gz;
using namespace gz::app;

namespace {

// The fake SD card, with a cmd.txt that can be made impossible to delete, and files impossible to read.
class LockableFs final : public platform::IFileSystem {
 public:
  test::FakeFileSystem fs;
  bool cmd_locked = false;
  bool unreadable = false;
  bool direct_unreadable = false;  // remote_cmd.txt can't be read
  bool direct_locked = false;      // ... or deleted
  usize opens = 0;                 // files opened (open_file and read_file), found or not

  bool mount() noexcept override { return fs.mount(); }
  bool is_mounted() const noexcept override { return fs.is_mounted(); }
  Result<void, platform::FsError> create_dir(std::string_view p) noexcept override {
    return fs.create_dir(p);
  }
  Result<usize, platform::FsError> read_file(std::string_view p, std::span<u8> o) noexcept override {
    ++opens;
    if (direct_unreadable && p == kRemoteCmdPath && fs.exists(p))
      return Err(platform::FsError::IoError);
    return fs.read_file(p, o);
  }
  Result<void, platform::FsError> write_file(std::string_view p,
                                             std::span<const u8> d) noexcept override {
    return fs.write_file(p, d);
  }
  Result<void, platform::FsError> delete_file(std::string_view p) noexcept override {
    if ((cmd_locked && p == kToolCmdPath) || (direct_locked && p == kRemoteCmdPath))
      return Err(platform::FsError::IoError);
    return fs.delete_file(p);
  }
  Result<void, platform::FsError> create_file(std::string_view p, i64 s) noexcept override {
    return fs.create_file(p, s);
  }
  Result<platform::FsFileHandle, platform::FsError> open_file(
      std::string_view p, platform::OpenModes m) noexcept override {
    ++opens;
    return fs.open_file(p, m);
  }
  Result<i64, platform::FsError> file_size(platform::FsFileHandle h) noexcept override {
    return fs.file_size(h);
  }
  Result<usize, platform::FsError> read_at(platform::FsFileHandle h, i64 o,
                                           std::span<u8> out) noexcept override {
    if (unreadable)
      return Err(platform::FsError::IoError);
    return fs.read_at(h, o, out);
  }
  Result<void, platform::FsError> write_at(platform::FsFileHandle h, i64 o, std::span<const u8> d,
                                           bool f) noexcept override {
    return fs.write_at(h, o, d, f);
  }
  void close_file(platform::FsFileHandle h) noexcept override { fs.close_file(h); }
  Result<platform::FsDirHandle, platform::FsError> open_dir(
      std::string_view p, platform::OpenDirMode m) noexcept override {
    return fs.open_dir(p, m);
  }
  Result<usize, platform::FsError> read_dir(platform::FsDirHandle h,
                                            std::span<platform::DirEntry> o) noexcept override {
    return fs.read_dir(h, o);
  }
  void close_dir(platform::FsDirHandle h) noexcept override { fs.close_dir(h); }
  Result<void, platform::FsError> delete_tree(std::string_view p) noexcept override {
    return fs.delete_tree(p);
  }
  bool can_delete_tree() const noexcept override { return fs.can_delete_tree(); }
};

LockableFs g_fs;
platform::InputArbitrator g_arb;
std::string g_out;  // out.txt since the last clear_out()


bool magic = false;

void build_menu() {
  auto& ms = menu_system();
  ms.reset();
  MenuBuilder root(ms, ms.root_page());
  root.submenu("cheats", [](MenuBuilder& c) { c.toggle("infinite magic", magic); });
  root.back("close");
  ms.finalize_pages();
}

bool cmd_there() {
  u8 tmp[4]{};
  auto r = g_fs.fs.read_file(kToolCmdPath, tmp);
  return r.has_value() || r.error() == platform::FsError::BufferTooSmall;
}

void send(std::string_view text) {
  assert(g_fs.fs.write_file(kToolCmdPath, {reinterpret_cast<const u8*>(text.data()), text.size()}));
}

void clear_out() {
  (void)g_fs.fs.delete_file(kToolOutPath);
  g_out.clear();
}

void read_out() { g_out = g_fs.fs.read_text(kToolOutPath); }

// One frame of the game: the controller's read (nothing held), then the script.
void frame() {
  binds().update(0);
  remote_controller().tick(g_fs, g_arb);
  read_out();
}


// Frames until the script is taken and done (not past a wait it is still in).
void run_script(std::string_view text) {
  clear_out();
  send(text);
  for (u32 i = 0;
       i < 4 * RemoteController::kPollCalls && (cmd_there() || remote_controller().running()); ++i)
    frame();
}

void out_has(std::string_view want) {
  if (g_out.find(want) == std::string::npos) {
    std::fprintf(stderr, "out.txt has no \"%.*s\":\n%s", static_cast<int>(want.size()), want.data(),
                g_out.c_str());
    assert(false);
  }
}

bool out_lacks(std::string_view what) { return g_out.find(what) == std::string::npos; }

usize count(std::string_view what) {
  usize n = 0;
  for (usize at = g_out.find(what); at != std::string::npos; at = g_out.find(what, at + 1))
    ++n;
  return n;
}

// A row that builds its own page again (a list after a delete, a folder left) runs from a copy
// of itself: its press, its d-up/down and its setter keep their own captures to the end. The page
// is built again into the same pool chunk, so a row run in place would see the new row's.
u16 g_list_page = 0;
int g_seen = -1;

void build_list(int tag) {
  menu_system().rebuild_page(g_list_page, [tag](MenuBuilder& b) noexcept {
    b.buttons("row", 2,
              [tag](int) noexcept {
                build_list(tag + 1);
                g_seen = tag;
              })
        .on_move([tag](int) noexcept {
          build_list(tag + 1);
          g_seen = tag;
          return true;
        });
    b.dynamic_value(
        "value", [](StringSink& s) noexcept { s.cat("v"); }, true, {},
        [tag](int) noexcept {
          build_list(tag + 1);
          g_seen = tag;
        });
  });
}

// An edit that starts the next one in its place.
void start_chained_edit(int tag) {
  menu_system().start_edit([tag](u32, u32, u32) noexcept {
    start_chained_edit(tag + 1);
    g_seen = tag;
    return true;
  });
}

// One frame of the menu with these buttons held (pressed: those not held the frame before).
void menu_frame(u32 held) {
  static u32 was = 0;
  binds().update(held);
  menu_system().handle_binds(binds(), held, held & ~was);
  was = held;
}

void test_rows_that_rebuild_their_page() {
  auto& ms = menu_system();
  ms.reset();
  g_list_page = *ms.create_page("list");
  build_list(10);
  ms.open_chain(std::array<u16, 1>{g_list_page});
  assert(ms.is_open() && ms.current_page() == g_list_page && ms.page(g_list_page)->cursor == 0);
  menu_frame(platform::btn::L);  // the row's press
  menu_frame(0);
  assert(g_seen == 10);
  menu_frame(platform::btn::DDown);  // its d-down, which it takes
  menu_frame(0);
  assert(g_seen == 11 && ms.page(g_list_page)->cursor == 0);
  ms.show_item(1);
  menu_frame(platform::btn::DRight);  // the value row's setter
  menu_frame(0);
  assert(g_seen == 12);
  start_chained_edit(20);
  menu_frame(0);  // the edit's frame
  assert(g_seen == 20 && ms.editing());
  ms.stop_edit();
  ms.set_open(false);
}

// do with the menu closed: a row that opens the keyboard or goes to another page needs the menu.
// What it opened is closed (the keyboard too, put away with the menu), and the menu opens where it
// was.
u16 g_other_page = 0;

void test_do_with_the_menu_closed() {
  auto& ms = menu_system();
  ms.reset();
  g_other_page = *ms.create_page("other");
  u16 names = 0;
  MenuBuilder root(ms, ms.root_page());
  root.submenu("names", [&names](MenuBuilder& n) {
    names = n.page_id();
    n.action("rename", []() noexcept { ui::osk().open("name", "link"); });
    n.action("browse", []() noexcept { menu_system().goto_page(g_other_page); });
  });
  root.back("close");
  ms.finalize_pages();
  ms.open_chain(std::array<u16, 2>{ms.root_page(), names});
  ms.set_open(false);
  assert(ms.current_page() == names);

  run_script("do names/rename\n");
  out_has(" 1 err do: it opened something to type or pick in: that needs the menu\n");
  ms.set_open(true);
  assert(!ui::osk().active());
  ms.set_open(false);

  run_script("do names/browse\n");
  out_has(" 1 err do: it opened something to type or pick in: that needs the menu\n");
  assert(!ms.is_open() && ms.current_page() == names && ms.page(names)->parent() == ms.root_page());
}

// The game's memory: one block of the test's own, which can be made read-only.
class BlockMemory final : public platform::IMemory {
 public:
  uptr base = 0;
  usize size = 0;
  bool read_only = false;

  void begin_frame() noexcept override {}
  bool is_mapped(uptr addr, usize n, platform::MemPerms perm) noexcept override {
    const bool write = (perm.raw() & static_cast<u32>(platform::MemPerm::Write)) != 0;
    return addr >= base && n <= size && addr - base <= size - n && !(write && read_only);
  }
  Result<void, platform::MemError> read_bytes(uptr addr, std::span<u8> out) noexcept override {
    if (!is_mapped(addr, out.size(), platform::MemPerm::Read))
      return Err(platform::MemError::Unmapped);
    std::memcpy(out.data(), reinterpret_cast<const void*>(addr), out.size());
    return {};
  }
  Result<void, platform::MemError> write_bytes(uptr addr, std::span<const u8> in) noexcept override {
    if (!is_mapped(addr, in.size(), platform::MemPerm::ReadWrite))
      return Err(platform::MemError::Unmapped);
    std::memcpy(reinterpret_cast<void*>(addr), in.data(), in.size());
    return {};
  }
};

template <typename T>
T value_at(const u8* p) {
  T v;
  std::memcpy(&v, p, sizeof(T));
  return v;
}

std::string hex(uptr v) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%#llx", static_cast<unsigned long long>(v));
  return buf;
}

// poke: typed values written in order, aligned, at most 16, only where writable; nothing is
// written on an error. peek's address is read by the same parser.
void test_poke() {
  alignas(8) static u8 poked[160];
  static BlockMemory mem;
  mem.base = reinterpret_cast<uptr>(poked);
  mem.size = sizeof poked;
  const game::GameEnv before = game::active_env();
  game::set_active_env(game::GameEnv{&mem, mem.base, &game::kBuilds[1]});
  const auto at = [](usize off) { return hex(reinterpret_cast<uptr>(poked) + off); };

  run_script("poke " + at(0) + " u32 0xdeadbeef 12\n" +                                  // 1
             "poke " + at(2) + " u32 1\n" +                                              // 2
             "poke " + at(0).substr(2) + " u32 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17\n" +  // 3
             "poke " + at(0) + " u32\n" +                                                // 4
             "poke " + at(0) + " u32 0x100000000\n" +                                    // 5
             "poke " + at(0) + " u32 5 zz\n" +                                           // 6
             "poke 0 u32 1\npoke\npoke 0x u32 1\npoke 10000000000000000 u32 1\n" +       // 7-10
             "poke " + at(0) + " u32 0x\n" +                                             // 11
             "poke " + at(0) + " i32 1\n" +                                              // 12
             "poke " + at(0) + " u8 256\n" +                                             // 13
             "poke " + at(0) + " u8 -129\n" +                                            // 14
             "poke " + at(0) + " f32 x\n" +                                              // 15
             "poke " + at(0) + " u64 18446744073709551616\n" +                           // 16
             "poke " + at(156) + " u32 1 2\n" +                                          // 17
             "poke " + at(0) + " f64 1e5\n");                                            // 18
  out_has(" 1 | " + at(0) + " was 0 now 0xdeadbeef\n");
  out_has(" 1 | " + at(4) + " was 0 now 0xc\n");
  out_has(" 1 ok poke " + at(0) + " u32 2\n");
  assert(value_at<u32>(poked) == 0xdeadbeefu && value_at<u32>(poked + 4) == 12);
  out_has(" 2 err poke: " + at(2) + " isn't aligned to u32\n");
  out_has(" 3 err poke: a hex address, a type (u8 u16 u32 u64 f32 f64), then 1 to 16 values\n");
  out_has(" 4 err poke: a hex address, a type");
  out_has(" 5 err poke: 0x100000000 doesn't fit in u32\n");
  out_has(" 6 err poke: zz doesn't fit in u32\n");
  out_has(" 7 err poke: 0 isn't writable\n");
  out_has(" 8 err poke: a hex address, a type");
  out_has(" 9 err poke: a hex address, a type");
  out_has(" 10 err poke: a hex address, a type");
  out_has(" 11 err poke: 0x doesn't fit in u32\n");
  out_has(" 12 err poke: a hex address, a type");
  out_has(" 13 err poke: 256 doesn't fit in u8\n");
  out_has(" 14 err poke: -129 doesn't fit in u8\n");
  out_has(" 15 err poke: x isn't a number\n");
  out_has(" 16 err poke: 18446744073709551616 doesn't fit in u64\n");
  out_has(" 17 err poke: " + at(156) + " isn't writable\n");  // the second value is past the end
  out_has(" 18 err poke: 1e5 isn't a number\n");
  for (usize i = 8; i < sizeof poked; ++i)
    assert(poked[i] == 0);

  run_script("poke " + at(8) + " u8 -1 0x7f -128\n" +                                    // 1
             "poke " + at(12) + " U16 -2 65535\n" +                                      // 2
             "poke " + at(16) + " u64 0x1122334455667788 18446744073709551615\n" +       // 3
             "poke " + at(32) + " f32 1.5 -2\n" +                                        // 4
             "poke " + at(40) + " u32 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 0xffffffff\n" +  // 5
             "poke " + at(104) + " f64 0.1 -2.5\n" +                                     // 6
             "poke " + at(108) + " f64 1\n" +                                            // 7
             "poke " + at(120) + " f64 y\n" +                                            // 8
             "poke " + at(120) + " f64 0.3 -.25 123456.789 1234567890123456\n");         // 9
  assert(poked[8] == 0xff && poked[9] == 0x7f && poked[10] == 0x80 && poked[11] == 0);
  out_has(" 1 | " + at(8) + " was 0 now 0xff\n");
  assert(value_at<u16>(poked + 12) == 0xfffe && value_at<u16>(poked + 14) == 0xffff);
  out_has(" 2 ok poke " + at(12) + " U16 2\n");
  assert(value_at<u64>(poked + 16) == 0x1122334455667788ull && value_at<u64>(poked + 24) == ~u64{0});
  assert(value_at<f32>(poked + 32) == 1.5f && value_at<f32>(poked + 36) == -2.0f);
  out_has(" was 0 now 1.5\n");
  out_has(" was 0 now -2\n");
  out_has(" 4 ok poke " + at(32) + " f32 2\n");
  out_has(" 5 ok poke " + at(40) + " u32 16\n");
  assert(value_at<u32>(poked + 40 + 60) == 0xffffffffu);
  assert(value_at<f64>(poked + 104) == 0.1 && value_at<f64>(poked + 112) == -2.5);
  out_has(" was 0 now 0.10000000000000001\n");
  out_has(" was 0 now -2.5\n");
  out_has(" 6 ok poke " + at(104) + " f64 2\n");
  out_has(" 7 err poke: " + at(108) + " isn't aligned to f64\n");
  out_has(" 8 err poke: y isn't a number\n");
  assert(value_at<f64>(poked + 120) == 0.3 && value_at<f64>(poked + 128) == -0.25);
  assert(value_at<f64>(poked + 136) == 123456.789 && value_at<f64>(poked + 144) == 1234567890123456.0);
  for (usize i = 152; i < sizeof poked; ++i)
    assert(poked[i] == 0);

  run_script("poke " + at(0) + " u32 5\n");
  out_has(" was 0xdeadbeef now 0x5\n");
  mem.read_only = true;
  run_script("poke " + at(0) + " u32 7\npeek " + at(0) + " 8\npeek\npeek 10000000000000000\npeek zz\npeek " +
             at(0).substr(2) + " 8\n");  // the address without 0x
  mem.read_only = false;
  out_has(" 1 err poke: " + at(0) + " isn't writable\n");
  out_has(" 2 | +00000 0000000c00000005\n");
  out_has(" 2 ok peek " + at(0) + " 8\n");
  out_has(" 3 err peek: a hex address, then how many bytes (up to 256)\n");
  out_has(" 4 err peek: a hex address, then how many bytes (up to 256)\n");
  out_has(" 5 err peek: a hex address, then how many bytes (up to 256)\n");
  out_has(" 6 | +00000 0000000c00000005\n");
  out_has(" 6 ok peek " + at(0) + " 8\n");
  assert(value_at<u32>(poked) == 5);

  game::set_active_env(before);
}

}  // namespace

int main() {
  assert(g_fs.mount());  // remote control needs the SD card
  build_menu();
  auto& rc = remote_controller();

  // Off: the file is left alone.
  core_settings().remote_control = false;
  send("echo no\n");
  for (int i = 0; i < 20; ++i)
    frame();
  assert(cmd_there() && g_out.empty());
  core_settings().remote_control = true;

  // A script is taken (deleted) on the poll's sixth call, its lines run in order, each with a
  // result, then "end". Every line counts, the id line, blanks and comments too.
  clear_out();
  send("# a comment\n\nid t1\necho hello  there \r\nnonsense 1\n");
  for (u32 i = 0; i + 1 < RemoteController::kPollCalls; ++i)
    frame();
  assert(cmd_there());
  frame();
  assert(!cmd_there() && !rc.running());
  out_has(" t1 4 ok hello  there\n");
  out_has(" t1 5 err not a command: nonsense\n");
  out_has(" t1 end\n");
  assert(g_out.starts_with("0 t1 4 ok"));  // the game's frame counter (none on the host)

  // fire: the command reads as pressed that frame, as held for the frames asked, then not.
  clear_out();
  send("fire savepos\nwait 2\nfire rise 3\n");
  for (u32 i = 0; i + 1 < RemoteController::kPollCalls; ++i)
    frame();
  assert(!binds().triggered(Command::SavePos));
  frame();
  assert(binds().triggered(Command::SavePos) && rc.running() && !cmd_there());
  frame();
  assert(!binds().triggered(Command::SavePos) && !binds().active(Command::SavePos) &&
         !binds().triggered(Command::Rise));
  frame();  // the wait's second frame: the next line runs
  assert(binds().triggered(Command::Rise) && binds().held(Command::Rise, 0) && !rc.running());
  for (int i = 0; i < 3; ++i) {
    frame();
    assert(!binds().triggered(Command::Rise) && binds().held(Command::Rise, 0));
  }
  frame();
  assert(!binds().held(Command::Rise, 0));
  out_has(" 1 ok fire savepos\n");
  out_has(" 3 ok fire rise\n");
  run_script("fire nothing\nfire rise x\nfire bind_menu\nfire MENU_UP\n");
  out_has(" 1 err fire: not a command (settings.ini's bind_<key> names: savepos, loadpos, ragdoll...)\n");
  out_has(" 2 err fire: a number of frames to hold it\n");
  out_has(" 3 err fire: not a command");
  out_has(" 4 ok fire menu_up\n");

  // Menu items by name: any case and spacing, a label's bind left out, #n and @n.
  run_script("set cheats/infinite magic = on\nget CHEATS / Infinite Magic\ndo cheats/infinite magic\n");
  out_has(" 1 ok check = on\n");
  out_has(" 2 ok check = on\n");
  out_has(" 3 ok check = off\n");
  assert(!magic);

  // onerr stop: the first failing line ends the script (and what it waits for); onerr go: on.
  run_script("onerr STOP\necho a\nwait until\necho b\n");
  out_has(" 1 ok onerr STOP\n");
  out_has(" 3 err wait until:");
  out_has(" - end (onerr stop)\n");
  assert(out_lacks(" ok b\n"));
  clear_out();
  send("onerr stop\nwait until choice max 3\necho b\n");
  for (u32 i = 0; i < RemoteController::kPollCalls + 10 && (cmd_there() || rc.running()); ++i)
    frame();
  out_has(" 2 err until: not met after 3 frames\n");
  out_has("end (onerr stop)\n");
  assert(out_lacks(" ok b\n"));
  run_script("wait until\necho c\nonerr x\n");  // a new script starts with onerr go
  out_has(" 2 ok c\n");
  out_has(" 3 err onerr: stop (end the script at a line that fails) or go\n");


  // repeat ... end: the lines between again and again, inside one another, with waits.
  run_script("repeat 3\necho a  b\nrepeat 2\necho c\nend\nend\necho d\nend\nrepeat x\n"
             "repeat until x\nrepeat UNTIL\n");
  assert(count(" 2 ok a  b\n") == 3 && count(" 4 ok c\n") == 6);
  out_has(" 7 ok d\n");
  out_has(" 8 err end: no repeat to end\n");
  out_has(" 9 err repeat: how many times\n");
  out_has(" 10 err repeat until: control");
  out_has(" 11 err repeat: how many times\n");
  run_script("repeat 1\nrepeat 1\nrepeat 1\nrepeat 1\nrepeat 1\n");
  out_has(" 5 err repeat: more than 4 inside one another\n");
  clear_out();
  send("repeat 3\ninput A for 1\nwait 2\nend\necho done\n");
  for (u32 i = 0; i < RemoteController::kPollCalls; ++i)
    frame();
  int on = 0;
  for (int i = 0; i < 8 && rc.running(); ++i) {
    on += g_arb.remote_active ? 1 : 0;
    frame();
  }
  assert(on == 3 && !rc.running());  // A on one frame of every two, three times
  out_has(" 5 ok done\n");


  // An empty cmd.txt is taken and ends at once; one too long isn't run; one that can't be deleted
  // isn't run, and is said once.
  run_script("");
  out_has("0 - end\n");
  clear_out();
  send(std::string(RemoteController::kScriptMax, 'x'));
  for (u32 i = 0; i < 2 * RemoteController::kPollCalls; ++i)
    frame();
  assert(!cmd_there() && !rc.running());
  out_has(" - 0 err cmd.txt is over 65535 bytes: not run\n");
  out_has(" - end\n");
  // ... answered under its id, read from its start, so tools/remote.py sees the answer and the end
  clear_out();
  send("id big\n" + std::string(RemoteController::kScriptMax, 'x'));
  for (u32 i = 0; i < 2 * RemoteController::kPollCalls; ++i)
    frame();
  assert(!cmd_there() && !rc.running());
  out_has(" big 0 err cmd.txt is over 65535 bytes: not run\n");
  out_has(" big end\n");
  // ... its id line found after comments, within its first 1024 bytes
  clear_out();
  send("# " + std::string(300, 'c') + "\n\n# " + std::string(500, 'c') + "\nid far\n" +
       std::string(RemoteController::kScriptMax, 'x'));
  for (u32 i = 0; i < 2 * RemoteController::kPollCalls; ++i)
    frame();
  out_has(" far 0 err cmd.txt is over 65535 bytes: not run\n");
  out_has(" far end\n");
  // ... and not from a line cut at its 1024th byte
  clear_out();
  send(std::string(1018, '\n') + "id cutoff\n" + std::string(RemoteController::kScriptMax, 'x'));
  for (u32 i = 0; i < 2 * RemoteController::kPollCalls; ++i)
    frame();
  out_has(" - 0 err cmd.txt is over 65535 bytes: not run\n");
  out_has(" - end\n");
  // ... nor from a first line that reaches past it
  clear_out();
  send(std::string(1020, ' ') + "id cutoff\n" + std::string(RemoteController::kScriptMax, 'x'));
  for (u32 i = 0; i < 2 * RemoteController::kPollCalls; ++i)
    frame();
  out_has(" - 0 err cmd.txt is over 65535 bytes: not run\n");
  out_has(" - end\n");
  clear_out();
  g_fs.cmd_locked = true;
  send("echo twice\n");
  for (u32 i = 0; i < 5 * RemoteController::kPollCalls; ++i)
    frame();
  out_has(" - 0 err cmd.txt can't be deleted: not run\n");
  assert(count("err") == 1 && count(" - end\n") == 1 && out_lacks("twice"));
  g_fs.cmd_locked = false;
  (void)g_fs.fs.delete_file(kToolCmdPath);  // the sender takes it away: the next is run again
  for (u32 i = 0; i < 2 * RemoteController::kPollCalls; ++i)
    frame();
  // one that can't be read is taken away and not run (not run as an empty script); the script ends
  clear_out();
  g_fs.unreadable = true;
  send("echo unread\n");
  for (u32 i = 0; i < 2 * RemoteController::kPollCalls; ++i)
    frame();
  g_fs.unreadable = false;
  assert(!cmd_there() && !rc.running());
  out_has(" - 0 err cmd.txt can't be read: not run\n");
  out_has(" - end\n");
  assert(out_lacks("unread") && count(" end\n") == 1);

  // A long script: at most kLinesPerTick lines a frame, all of them in the end.
  std::string many;
  for (int i = 0; i < 200; ++i)
    many += "echo line " + std::to_string(i) + "\n";
  clear_out();
  send(many);
  for (u32 i = 0; i < RemoteController::kPollCalls; ++i)
    frame();
  assert(rc.running() && count(" ok line ") == RemoteController::kLinesPerTick);
  for (int i = 0; i < 4; ++i)
    frame();
  out_has(" 200 ok line 199\n");
  out_has(" - end\n");

  // A line is read up to 511 characters, and a line of out.txt is at most 479.
  run_script("echo " + std::string(600, 'y') + "\n");
  out_has("0 - 1 ok " + std::string(469, 'y') + "\n");

  // The direct protocol: remote_cmd.txt's results overwrite remote_out.txt once it's done.
  const std::string_view direct = "cheat energy on\necho hello\n";
  assert(g_fs.fs.write_file(kRemoteCmdPath,
                            {reinterpret_cast<const u8*>(direct.data()), direct.size()}));
  for (u32 i = 0; i < RemoteController::kDirectPollEvery * RemoteController::kPollCalls; ++i)
    frame();
  assert(features::cheats_feature().inf_energy);
  const std::string direct_out = g_fs.fs.read_text(kRemoteOutPath);
  assert(direct_out.find("1 ok cheat energy=on\n") != std::string::npos);
  assert(direct_out.find("2 ok hello\n") != std::string::npos);


  // No SD card: remote control is off.
  g_fs.fs.unmount_for_test();
  send("echo nothing\n");
  for (u32 i = 0; i < 2 * RemoteController::kPollCalls; ++i)
    frame();
  assert(cmd_there() && !rc.running());
  (void)g_fs.fs.mount();
  (void)g_fs.fs.delete_file(kToolCmdPath);

  // A remote_cmd.txt too long to run or unreadable is deleted, not read again at every look, and
  // answered with why it wasn't run.
  const auto direct_refused = [&](std::string_view text, std::string_view answer) {
    (void)g_fs.fs.delete_file(kRemoteOutPath);
    assert(g_fs.fs.write_file(kRemoteCmdPath, {reinterpret_cast<const u8*>(text.data()), text.size()}));
    for (u32 i = 0; i < RemoteController::kDirectPollEvery * RemoteController::kPollCalls; ++i)
      frame();
    assert(!g_fs.fs.exists(kRemoteCmdPath) && !rc.running());
    assert(g_fs.fs.read_text(kRemoteOutPath) == answer);
  };
  direct_refused(std::string(RemoteController::kScriptMax + 10, 'x'),
                 "0 err remote_cmd.txt is over 65535 bytes: not run\n");
  g_fs.direct_unreadable = true;
  direct_refused("echo unread\n", "0 err remote_cmd.txt can't be read: not run\n");
  g_fs.direct_unreadable = false;
  // A refused one leaves a cmd.txt script's trace alone: every line of it goes to out.txt, under its

  // One that can't be deleted isn't run, and is answered once, not at every look; once it has gone
  // the next is run.
  for (const std::string& locked : {std::string("echo locked\n"),
                                    std::string(RemoteController::kScriptMax + 10, 'x')}) {
    (void)g_fs.fs.delete_file(kRemoteOutPath);
    g_fs.direct_locked = true;
    assert(g_fs.fs.write_file(kRemoteCmdPath, {reinterpret_cast<const u8*>(locked.data()), locked.size()}));
    for (u32 i = 0; i < RemoteController::kDirectPollEvery * RemoteController::kPollCalls; ++i)
      frame();
    assert(g_fs.fs.read_text(kRemoteOutPath) == "0 err remote_cmd.txt can't be deleted: not run\n");
    (void)g_fs.fs.delete_file(kRemoteOutPath);
    for (u32 i = 0; i < 5 * RemoteController::kDirectPollEvery * RemoteController::kPollCalls; ++i)
      frame();
    assert(g_fs.fs.exists(kRemoteCmdPath) && !g_fs.fs.exists(kRemoteOutPath) && !rc.running());
    g_fs.direct_locked = false;
    (void)g_fs.fs.delete_file(kRemoteCmdPath);  // the sender takes it away
    for (u32 i = 0; i < RemoteController::kDirectPollEvery * RemoteController::kPollCalls; ++i)
      frame();
    const std::string_view next = "echo back\n";
    assert(g_fs.fs.write_file(kRemoteCmdPath, {reinterpret_cast<const u8*>(next.data()), next.size()}));
    for (u32 i = 0; i < RemoteController::kDirectPollEvery * RemoteController::kPollCalls; ++i)
      frame();
    assert(!g_fs.fs.exists(kRemoteCmdPath) && g_fs.fs.read_text(kRemoteOutPath) == "1 ok back\n");
  }
  // ... while it stays, every look tries the delete again: once one works, the file there then (one

  // An empty one is left for its sender to write, and not answered.
  (void)g_fs.fs.delete_file(kRemoteOutPath);
  assert(g_fs.fs.write_file(kRemoteCmdPath, {}));
  for (u32 i = 0; i < 2 * RemoteController::kDirectPollEvery * RemoteController::kPollCalls; ++i)
    frame();
  assert(g_fs.fs.exists(kRemoteCmdPath) && !g_fs.fs.exists(kRemoteOutPath) && !rc.running());
  // ... and run once it has lines
  {
    const std::string_view late = "echo late\n";
    assert(g_fs.fs.write_file(kRemoteCmdPath, {reinterpret_cast<const u8*>(late.data()), late.size()}));
    for (u32 i = 0; i < RemoteController::kDirectPollEvery * RemoteController::kPollCalls; ++i)
      frame();
    assert(!g_fs.fs.exists(kRemoteCmdPath) && g_fs.fs.read_text(kRemoteOutPath) == "1 ok late\n");
  }

  // A direct answer longer than 7712 bytes (the size a first part can be written at) ends with a
  // line "end", in one part or several; a shorter one is written whole without it. The next answer
  // replaces it.
  static_assert(RemoteController::kDirectShortMax == 7712);  // the number docs/MANUAL.md gives
  const auto direct_run = [&](std::string_view script, u32 frames) {
    (void)g_fs.fs.delete_file(kRemoteOutPath);
    assert(g_fs.fs.write_file(kRemoteCmdPath, {reinterpret_cast<const u8*>(script.data()), script.size()}));
    for (u32 i = 0; i < RemoteController::kDirectPollEvery * RemoteController::kPollCalls + frames; ++i)
      frame();
    return g_fs.fs.read_text(kRemoteOutPath);
  };
  // A script of echo lines, all run in one frame, whose answer is `bytes` long: lines of 118
  // characters, the last one taking what's left.
  const auto echoes_of = [](usize bytes, std::string& script, std::string& want) {
    script.clear();
    want.clear();
    for (int i = 1; want.size() < bytes; ++i) {
      const std::string head = std::to_string(i) + " ok ";
      const usize left = bytes - want.size();
      const std::string text(left > 250 ? 118 : left - head.size() - 1, 'r');
      script += "echo " + text + "\n";
      want += head + text + "\n";
    }
    assert(want.size() == bytes);
    assert(static_cast<usize>(std::ranges::count(script, '\n')) <= RemoteController::kLinesPerTick);
  };
  {
    std::string script, want;
    echoes_of(RemoteController::kDirectShortMax, script, want);
    assert(direct_run(script, 0) == want && !rc.running());
    echoes_of(RemoteController::kDirectShortMax + 1, script, want);
    assert(direct_run(script, 0) == want + "end\n" && !rc.running());
  }

  // Idle, with neither command file there: the files opened a second (60 calls).
  (void)g_fs.fs.delete_file(kToolCmdPath);
  (void)g_fs.fs.delete_file(kRemoteCmdPath);
  g_fs.opens = 0;
  for (int i = 0; i < 600; ++i)
    remote_controller().tick(g_fs, g_arb);
  std::printf("test_remote: %zu files opened a second while idle\n", g_fs.opens / 10);
  assert(g_fs.opens == 110);  // cmd.txt ten times a second, remote_cmd.txt once

  test_rows_that_rebuild_their_page();
  test_do_with_the_menu_closed();
  test_poke();

  // remote_toggle parsing shared by feature verbs.
  static_assert(remote_toggle("", false) == true && remote_toggle("off", true) == false);
  static_assert(remote_toggle("1", false) == true && !remote_toggle("maybe", false).has_value());

  std::printf("test_remote: all checks passed\n");
  return 0;
}
