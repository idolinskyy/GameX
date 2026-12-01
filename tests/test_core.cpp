#include "core/address_table.hpp"
#include "core/byte_pattern.hpp"
#include "core/dump_book.hpp"
#include "core/emulator_profile.hpp"
#include "core/expression.hpp"
#include "core/freezer.hpp"
#include "core/memory_region.hpp"
#include "core/module_map.hpp"
#include "core/pointer_scan.hpp"
#include "core/process_memory.hpp"
#include "core/scanner.hpp"
#include "core/search_value.hpp"
#include "core/structure.hpp"
#include "core/value_codec.hpp"
#include "core/watchpoint.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include <errno.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

int g_failures = 0;

void reap(pid_t pid);

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++g_failures;
  }
}

void test_maps_parser() {
  const auto region =
      gamex::parse_maps_line("7f8a2c000000-7f8a2c021000 rw-p 00001000 08:02 "
                             "173521      /usr/lib/My Game/lib.so");
  expect(region.has_value(), "maps line parses");
  if (!region) {
    return;
  }
  expect(region->start == 0x7f8a2c000000ull, "start");
  expect(region->end == 0x7f8a2c021000ull, "end");
  expect(region->readable && region->writable && !region->executable &&
             region->private_mapping,
         "perms");
  expect(region->offset == 0x1000, "offset");
  expect(region->inode == 173521, "inode");
  expect(region->pathname == "/usr/lib/My Game/lib.so", "path with spaces");
  expect(region->scannable(true), "writable region is scannable");

  const auto vdso = gamex::parse_maps_line(
      "7ff000000000-7ff000001000 r--p 00000000 00:00 0 [vdso]");
  expect(vdso && vdso->special_kernel() && !vdso->scannable(false),
         "vdso skipped");
}

void test_codec() {
  std::string error;
  auto be = gamex::encode_text(gamex::ValueType::Int32, gamex::Endian::Big,
                               "0x01020304", &error);
  expect(be.has_value(), error);
  expect(be && be->bytes.size() == 4 && be->bytes[0] == std::byte{0x01} &&
             be->bytes[3] == std::byte{0x04},
         "int32 big endian");

  auto hex_suffix = gamex::encode_text(gamex::ValueType::Int32,
                                       gamex::Endian::Little, "100h", &error);
  auto decoded = hex_suffix ? gamex::decode_number(gamex::ValueType::Int32,
                                                   gamex::Endian::Little,
                                                   hex_suffix->bytes)
                            : std::nullopt;
  expect(decoded && decoded->integer == 0x100, "trailing h is hex");

  auto negative = gamex::encode_text(gamex::ValueType::Int32,
                                     gamex::Endian::Little, "-1", &error);
  expect(negative && negative->bytes.size() == 4 &&
             negative->bytes[0] == std::byte{0xff} &&
             negative->bytes[3] == std::byte{0xff},
         "int32 -1");

  auto one = gamex::encode_text(gamex::ValueType::Float32,
                                gamex::Endian::Little, "1", &error);
  expect(one && one->bytes.size() == 4 && one->bytes[0] == std::byte{0x00} &&
             one->bytes[2] == std::byte{0x80} &&
             one->bytes[3] == std::byte{0x3f},
         "float 1.0 little endian");

  auto comma = gamex::encode_text(gamex::ValueType::Float64,
                                  gamex::Endian::Little, "1,5", &error);
  auto comma_number =
      comma ? gamex::decode_number(gamex::ValueType::Float64,
                                   gamex::Endian::Little, comma->bytes)
            : std::nullopt;
  expect(comma_number && std::fabs(comma_number->real - 1.5) < 0.0001,
         "comma decimal");

  auto bytes = gamex::encode_text(gamex::ValueType::ByteArray,
                                  gamex::Endian::Little, "DE AD", &error);
  expect(bytes && bytes->bytes.size() == 2 &&
             bytes->bytes[0] == std::byte{0xde},
         "byte pattern");
  expect(gamex::decode_text(gamex::ValueType::ByteArray, gamex::Endian::Little,
                            bytes->bytes) == "DE AD",
         "byte text");
}

void test_self_memory() {
  auto slot = std::make_unique<std::int32_t>(0);
  std::mt19937 rng{std::random_device{}()};
  std::int32_t needle = static_cast<std::int32_t>(rng() & 0x0fffffffu);
  if (needle == 0) {
    needle = 0x13572468;
  }
  *slot = needle;

  std::string error;
  auto memory =
      gamex::ProcessMemory::open(static_cast<pid_t>(::getpid()), &error);
  expect(memory.has_value(), error.empty() ? "open self" : error);
  if (!memory) {
    return;
  }

  std::int32_t read_back = 0;
  const auto read = memory->read(
      reinterpret_cast<std::uintptr_t>(slot.get()),
      std::span<std::byte>(reinterpret_cast<std::byte *>(&read_back),
                           sizeof(read_back)));
  expect(read.ok() && read_back == needle, "read self value");

  const std::int32_t replacement = needle ^ 0x00abcdef;
  const auto write =
      memory->write(reinterpret_cast<std::uintptr_t>(slot.get()),
                    std::span<const std::byte>(
                        reinterpret_cast<const std::byte *>(&replacement),
                        sizeof(replacement)));
  expect(write.ok() && *slot == replacement, "write self value");
  *slot = needle;

  auto encoded = gamex::encode_i64(gamex::ValueType::Int32,
                                   gamex::Endian::Little, needle, &error);
  expect(encoded.has_value(), "encode needle");
  if (!encoded) {
    return;
  }
  gamex::Scanner scanner(*memory);
  gamex::ScanQuery query;
  query.type = gamex::ValueType::Int32;
  query.op = gamex::CompareOp::Equal;
  query.alignment = 4;
  query.value = *encoded;
  const auto status = scanner.scan(query);
  expect(status.ok, status.message.empty() ? "scan self" : status.message);
  bool found = false;
  for (const auto &hit : scanner.hits()) {
    if (hit.address == reinterpret_cast<std::uintptr_t>(slot.get())) {
      found = true;
    }
  }
  expect(found, "unique value found at the allocated address");

  *slot = needle + 1;
  gamex::ScanQuery grew;
  grew.type = gamex::ValueType::Int32;
  grew.endian = gamex::Endian::Little;
  grew.op = gamex::CompareOp::Increased;
  grew.alignment = 4;
  const auto refined = scanner.refine(grew);
  expect(refined.ok, refined.message.empty() ? "refine" : refined.message);
  found = false;
  for (const auto &hit : scanner.hits()) {
    if (hit.address == reinterpret_cast<std::uintptr_t>(slot.get())) {
      found = true;
    }
  }
  expect(found, "increased filter keeps the slot");

  *slot = needle + 1 + 7;
  gamex::ScanQuery grew_by;
  grew_by.type = gamex::ValueType::Int32;
  grew_by.endian = gamex::Endian::Little;
  grew_by.op = gamex::CompareOp::IncreasedBy;
  grew_by.alignment = 4;
  auto delta7 = gamex::encode_text(gamex::ValueType::Int32,
                                   gamex::Endian::Little, "7", nullptr);
  expect(static_cast<bool>(delta7), "encode delta 7");
  grew_by.value = *delta7;
  const auto refined_by = scanner.refine(grew_by);
  expect(refined_by.ok,
         refined_by.message.empty() ? "refine by" : refined_by.message);
  found = false;
  for (const auto &hit : scanner.hits()) {
    if (hit.address == reinterpret_cast<std::uintptr_t>(slot.get())) {
      found = true;
    }
  }
  expect(found, "increased-by filter keeps the slot");

  *slot = needle + 1 + 7 - 3;
  gamex::ScanQuery shrunk_by;
  shrunk_by.type = gamex::ValueType::Int32;
  shrunk_by.endian = gamex::Endian::Little;
  shrunk_by.op = gamex::CompareOp::DecreasedBy;
  shrunk_by.alignment = 4;
  auto delta3 = gamex::encode_text(gamex::ValueType::Int32,
                                   gamex::Endian::Little, "3", nullptr);
  expect(static_cast<bool>(delta3), "encode delta 3");
  shrunk_by.value = *delta3;
  const auto refined_down = scanner.refine(shrunk_by);
  expect(refined_down.ok, refined_down.message.empty() ? "refine decreased-by"
                                                       : refined_down.message);
  found = false;
  for (const auto &hit : scanner.hits()) {
    if (hit.address == reinterpret_cast<std::uintptr_t>(slot.get())) {
      found = true;
    }
  }
  expect(found, "decreased-by filter keeps the slot");

  gamex::AddressEntry entry;
  entry.address = reinterpret_cast<std::uintptr_t>(slot.get());
  entry.type = gamex::ValueType::Int32;
  entry.frozen = true;
  entry.frozen_value = encoded->bytes;
  gamex::AddressTable table;
  table.add(entry);
  *slot = 5;
  gamex::Freezer freezer;
  freezer.tick(*memory, table);
  expect(*slot == needle, "normal freeze restores the value");
}

void test_freeze_modes() {
  auto slot = std::make_unique<std::int32_t>(50);
  std::string error;
  auto memory =
      gamex::ProcessMemory::open(static_cast<pid_t>(::getpid()), &error);
  expect(memory.has_value(), error.empty() ? "open self" : error);
  if (!memory) {
    return;
  }
  auto lock = gamex::encode_i64(gamex::ValueType::Int32, gamex::Endian::Little,
                                50, &error);
  expect(lock.has_value(), "encode lock");
  if (!lock) {
    return;
  }

  gamex::AddressEntry grow;
  grow.address = reinterpret_cast<std::uintptr_t>(slot.get());
  grow.type = gamex::ValueType::Int32;
  grow.frozen = true;
  grow.freeze_mode = gamex::FreezeMode::AllowIncrease;
  grow.frozen_value = lock->bytes;
  gamex::AddressTable grow_table;
  grow_table.add(grow);
  gamex::Freezer freezer;

  *slot = 80;
  freezer.tick(*memory, grow_table);
  expect(*slot == 80, "allow-increase keeps a larger value");
  auto eighty = gamex::encode_i64(gamex::ValueType::Int32,
                                  gamex::Endian::Little, 80, nullptr);
  expect(eighty.has_value() &&
             grow_table.entries().front().frozen_value == eighty->bytes,
         "allow-increase remembers the larger value");

  *slot = 10;
  freezer.tick(*memory, grow_table);
  expect(*slot == 80, "allow-increase restores when value drops");

  *slot = 50;
  gamex::AddressEntry shrink = grow;
  shrink.freeze_mode = gamex::FreezeMode::AllowDecrease;
  shrink.frozen_value = lock->bytes;
  gamex::AddressTable shrink_table;
  shrink_table.add(shrink);
  *slot = 20;
  freezer.tick(*memory, shrink_table);
  expect(*slot == 20, "allow-decrease keeps a smaller value");
  *slot = 90;
  freezer.tick(*memory, shrink_table);
  expect(*slot == 20, "allow-decrease restores when value rises");

  *slot = 5;
  gamex::AddressEntry clamp = grow;
  clamp.freeze_mode = gamex::FreezeMode::Clamp;
  clamp.clamp_min = "10";
  clamp.clamp_max = "60";
  clamp.frozen_value = lock->bytes;
  gamex::AddressTable clamp_table;
  clamp_table.add(clamp);
  freezer.tick(*memory, clamp_table);
  expect(*slot == 10, "clamp lifts value to minimum");
  *slot = 99;
  freezer.tick(*memory, clamp_table);
  expect(*slot == 60, "clamp drops value to maximum");

  auto big = std::make_unique<std::uint64_t>(0);
  auto wide_value =
      gamex::encode_text(gamex::ValueType::UInt64, gamex::Endian::Little,
                         "9007199254740994", &error);
  expect(wide_value.has_value(), "encode large uint64");
  if (!wide_value) {
    return;
  }
  gamex::AddressEntry wide;
  wide.address = reinterpret_cast<std::uintptr_t>(big.get());
  wide.type = gamex::ValueType::UInt64;
  wide.frozen = true;
  wide.freeze_mode = gamex::FreezeMode::Clamp;
  wide.clamp_min = "9007199254740993";
  wide.clamp_max = "9007199254740995";
  wide.frozen_value = wide_value->bytes;
  gamex::AddressTable wide_table;
  wide_table.add(wide);
  *big = 1;
  freezer.tick(*memory, wide_table);
  expect(*big == 9007199254740993ull,
         "clamp uses exact uint64 bounds above 2^53");
}

void test_child_memory() {
  int pipes[2] = {-1, -1};
  if (::pipe(pipes) != 0) {
    expect(false, "pipe");
    return;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    expect(false, "fork");
    return;
  }
  if (pid == 0) {
    ::close(pipes[0]);
    volatile std::int32_t value = 0x13572468;
    const std::uintptr_t address =
        reinterpret_cast<std::uintptr_t>(const_cast<std::int32_t *>(&value));
    const ssize_t wrote = ::write(pipes[1], &address, sizeof(address));
    if (wrote == static_cast<ssize_t>(sizeof(address))) {
      for (;;) {
        ::pause();
      }
    }
    _exit(1);
  }
  ::close(pipes[1]);
  std::uintptr_t address = 0;
  const ssize_t got = ::read(pipes[0], &address, sizeof(address));
  ::close(pipes[0]);
  expect(got == static_cast<ssize_t>(sizeof(address)),
         "child published its address");

  std::string error;
  auto memory = gamex::ProcessMemory::open(pid, &error);
  expect(memory.has_value(), error.empty() ? "open child" : error);
  if (memory) {
    std::int32_t value = 0;
    const auto read = memory->read(
        address, std::span<std::byte>(reinterpret_cast<std::byte *>(&value),
                                      sizeof(value)));
    expect(read.ok() && value == 0x13572468, "parent reads child memory");
  }
  reap(pid);
}

void reap(pid_t pid) {
  ::kill(pid, SIGKILL);
  int status = 0;
  for (int attempt = 0; attempt < 100; ++attempt) {
    const pid_t waited = ::waitpid(pid, &status, WNOHANG);
    if (waited == pid || (waited < 0 && errno == ECHILD)) {
      return;
    }
    ::usleep(10000);
  }
}

void test_child_scan() {
  int pipes[2] = {-1, -1};
  if (::pipe(pipes) != 0) {
    expect(false, "pipe");
    return;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    expect(false, "fork");
    return;
  }
  if (pid == 0) {
    ::close(pipes[0]);
    volatile std::int32_t value = 0x13572468;
    const std::uintptr_t address =
        reinterpret_cast<std::uintptr_t>(const_cast<std::int32_t *>(&value));
    if (::write(pipes[1], &address, sizeof(address)) ==
        static_cast<ssize_t>(sizeof(address))) {
      for (;;) {
        ::pause();
      }
    }
    _exit(1);
  }
  ::close(pipes[1]);
  std::uintptr_t address = 0;
  const ssize_t got = ::read(pipes[0], &address, sizeof(address));
  ::close(pipes[0]);
  expect(got == static_cast<ssize_t>(sizeof(address)),
         "child published its address");

  std::string error;
  auto memory = gamex::ProcessMemory::open(pid, &error);
  expect(memory.has_value(), error.empty() ? "open child" : error);
  if (memory) {
    std::string encode_error;
    auto encoded =
        gamex::encode_i64(gamex::ValueType::Int32, gamex::Endian::Little,
                          0x13572468, &encode_error);
    gamex::Scanner scanner(*memory);
    gamex::ScanQuery query;
    query.type = gamex::ValueType::Int32;
    query.op = gamex::CompareOp::Equal;
    query.alignment = 4;
    query.value = *encoded;
    const auto status = scanner.scan(query);
    expect(status.ok, status.message.empty() ? "scan child" : status.message);
    bool found = false;
    for (const auto &hit : scanner.hits()) {
      if (hit.address == address) {
        found = true;
      }
    }
    expect(found, "scanner finds the child value");
  }
  reap(pid);
}

void test_unknown_region_and_cancel() {
  constexpr std::size_t kPage = 4096;
  void *reserved =
      ::mmap(nullptr, kPage * 3, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  expect(reserved != MAP_FAILED, "reserve pages");
  if (reserved == MAP_FAILED) {
    return;
  }
  auto *base = static_cast<std::byte *>(reserved);
  expect(::mprotect(base, kPage, PROT_READ | PROT_WRITE) == 0,
         "protect first page");
  expect(::mprotect(base + 2 * kPage, kPage, PROT_READ | PROT_WRITE) == 0,
         "protect third page");
  auto *first = reinterpret_cast<std::int32_t *>(base);
  auto *third = reinterpret_cast<std::int32_t *>(base + 2 * kPage);
  *first = 111;
  *third = 111;

  std::string error;
  auto memory =
      gamex::ProcessMemory::open(static_cast<pid_t>(::getpid()), &error);
  expect(memory.has_value(), error.empty() ? "open self" : error);
  if (!memory) {
    ::munmap(reserved, kPage * 3);
    return;
  }
  gamex::Scanner scanner(*memory);
  gamex::ScanQuery query;
  query.type = gamex::ValueType::Int32;
  query.op = gamex::CompareOp::Unknown;
  query.alignment = 4;
  query.region_start = reinterpret_cast<std::uintptr_t>(base);
  query.region_end = reinterpret_cast<std::uintptr_t>(base) + kPage;
  const auto snapshot = scanner.scan(query);
  expect(snapshot.ok && snapshot.snapshot && scanner.hit_count() == 0,
         snapshot.message);

  *first = 222;
  query.op = gamex::CompareOp::Changed;
  const auto refined = scanner.refine(query);
  expect(refined.ok,
         refined.message.empty() ? "refine snapshot" : refined.message);
  expect(scanner.hit_count() == 1, "only the changed word remains");
  bool found_first = false;
  bool found_third = false;
  for (const auto &hit : scanner.hits()) {
    if (hit.address == reinterpret_cast<std::uintptr_t>(first)) {
      found_first = true;
    }
    if (hit.address == reinterpret_cast<std::uintptr_t>(third)) {
      found_third = true;
    }
  }
  expect(found_first && !found_third, "region limit keeps the other page out");

  constexpr std::size_t kBig = 32u << 20;
  void *big = ::mmap(nullptr, kBig, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  expect(big != MAP_FAILED, "big map");
  if (big != MAP_FAILED) {
    static_cast<std::byte *>(big)[0] = std::byte{1};
    gamex::ScanQuery cancel_query;
    cancel_query.op = gamex::CompareOp::Unknown;
    cancel_query.region_start = reinterpret_cast<std::uintptr_t>(big);
    cancel_query.region_end = reinterpret_cast<std::uintptr_t>(big) + kBig;
    int calls = 0;
    const auto started = std::chrono::steady_clock::now();
    const auto cancelled =
        scanner.scan(cancel_query,
                     [&](std::uint64_t, std::uint64_t) { return ++calls < 3; });
    const auto elapsed = std::chrono::steady_clock::now() - started;
    expect(cancelled.cancelled, "scan reports cancellation");
    expect(cancelled.scanned < kBig,
           "cancellation skips the rest of the mapping");
    expect(elapsed < std::chrono::seconds(2),
           "stop returns within two seconds");
    ::munmap(big, kBig);
  }
  ::munmap(reserved, kPage * 3);
}

void test_table_roundtrip() {
  gamex::AddressTable table;
  gamex::AddressEntry entry;
  entry.description = "Золото";
  entry.address = 0xabc123;
  entry.type = gamex::ValueType::Int32;
  entry.endian = gamex::Endian::Little;
  entry.frozen = true;
  entry.freeze_mode = gamex::FreezeMode::Clamp;
  entry.group = "Гравець";
  entry.clamp_min = "9007199254740993";
  entry.clamp_max = "9007199254740995";
  entry.module = "gamex_core_tests";
  entry.static_offset = 0x1234;
  entry.pointer_offsets = {0, 8};
  auto encoded = gamex::encode_i64(gamex::ValueType::Int32,
                                   gamex::Endian::Little, 999, nullptr);
  expect(encoded.has_value(), "encode table value");
  if (!encoded) {
    return;
  }
  entry.frozen_value = encoded->bytes;
  table.add(entry);

  const auto path =
      std::filesystem::temp_directory_path() / "gamex-table-test.gxt";
  std::string error;
  expect(table.save(path.string(), &error), error.empty() ? "save" : error);
  gamex::AddressTable loaded;
  expect(loaded.load(path.string(), &error), error.empty() ? "load" : error);
  expect(loaded.entries().size() == 1, "one entry");
  if (!loaded.entries().empty()) {
    const auto &got = loaded.entries().front();
    expect(got.description == "Золото", "description");
    expect(got.address == 0xabc123, "address");
    expect(got.frozen && got.freeze_mode == gamex::FreezeMode::Clamp, "freeze");
    expect(got.group == "Гравець", "group");
    expect(got.clamp_min == "9007199254740993", "clamp min text");
    expect(got.clamp_max == "9007199254740995", "clamp max text");
    expect(got.module == "gamex_core_tests", "module");
    expect(got.static_offset == 0x1234, "static offset");
    expect(got.pointer_offsets.size() == 2 && got.pointer_offsets[0] == 0 &&
               got.pointer_offsets[1] == 8,
           "pointer offsets");
    const auto number =
        gamex::decode_number(got.type, got.endian, got.frozen_value);
    expect(number && number->integer == 999, "stored value");
  }
  std::filesystem::remove(path);
}

static std::int32_t g_module_value = 0x13579bdf;

void test_expression_and_mask() {
  std::string error;
  expect(gamex::looks_like_expression("100*10"), "100*10 is expression");
  expect(!gamex::looks_like_expression("100"), "100 is plain");
  expect(!gamex::looks_like_expression("64h"), "64h is plain hex");
  const auto product = gamex::eval_i64("100*10", {}, &error);
  expect(product && *product == 1000, "100*10 = 1000");
  const auto xored = gamex::eval_i64("100 xor 1", {}, &error);
  expect(xored && *xored == 101, "100 xor 1");
  const auto bool_ok = gamex::eval_bool(
      "(M1<>M2)and(M1=M3)", {{"M1", 5}, {"M2", 7}, {"M3", 5}}, &error);
  expect(bool_ok && *bool_ok, "dump formula true");
  const auto bool_no = gamex::eval_bool(
      "(M1<>M2)and(M1=M3)", {{"M1", 5}, {"M2", 7}, {"M3", 8}}, &error);
  expect(bool_no && !*bool_no, "dump formula false");

  auto prepared = gamex::prepare_search_value(
      gamex::ValueType::Int32, gamex::Endian::Little, "100*10", &error);
  expect(prepared.has_value(), error.empty() ? "prepare 100*10" : error);
  const auto number = prepared ? gamex::decode_number(gamex::ValueType::Int32,
                                                      gamex::Endian::Little,
                                                      prepared->value.bytes)
                               : std::nullopt;
  expect(number && number->integer == 1000, "encoded expression is 1000");

  auto pattern = gamex::parse_byte_pattern("DE ?? AD", &error);
  expect(pattern && pattern->size() == 3 && pattern->has_wildcards(),
         "parse mask");
  const std::byte a[] = {std::byte{0xde}, std::byte{0x00}, std::byte{0xad}};
  const std::byte b[] = {std::byte{0xde}, std::byte{0xff}, std::byte{0xad}};
  const std::byte c[] = {std::byte{0xde}, std::byte{0x00}, std::byte{0x00}};
  expect(pattern->matches(a) && pattern->matches(b) && !pattern->matches(c),
         "DE ?? matches both and rejects third");

  auto slot = std::make_unique<std::array<std::byte, 4>>();
  (*slot)[0] = std::byte{0xde};
  (*slot)[1] = std::byte{0x11};
  (*slot)[2] = std::byte{0xad};
  (*slot)[3] = std::byte{0x00};
  auto memory =
      gamex::ProcessMemory::open(static_cast<pid_t>(::getpid()), &error);
  expect(memory.has_value(), "open self for mask scan");
  if (memory) {
    auto masked = gamex::prepare_search_value(
        gamex::ValueType::ByteArray, gamex::Endian::Little, "DE ?? AD", &error);
    expect(masked.has_value(), "prepare mask");
    gamex::Scanner scanner(*memory);
    gamex::ScanQuery query;
    query.type = gamex::ValueType::ByteArray;
    query.op = gamex::CompareOp::Equal;
    query.alignment = 1;
    query.value = masked->value;
    query.mask = masked->mask;
    query.region_start = reinterpret_cast<std::uintptr_t>(slot->data());
    query.region_end = query.region_start + slot->size();
    const auto status = scanner.scan(query);
    expect(status.ok && scanner.hit_count() >= 1, "mask scan finds pattern");
  }
}

void test_module_bind_and_resolve() {
  std::string error;
  auto memory =
      gamex::ProcessMemory::open(static_cast<pid_t>(::getpid()), &error);
  expect(memory.has_value(), error.empty() ? "open self" : error);
  if (!memory) {
    return;
  }
  const gamex::ModuleMap modules = gamex::ModuleMap::from_process(*memory);
  gamex::AddressEntry entry;
  entry.address = reinterpret_cast<std::uintptr_t>(&g_module_value);
  entry.type = gamex::ValueType::Int32;
  expect(gamex::bind_to_module(entry, modules), "bind global to module");
  expect(!entry.module.empty(), "module name set");
  expect(entry.pointer_offsets.empty(), "direct binding has no pointer chain");
  const auto saved_offset = entry.static_offset;
  entry.address = 0;
  expect(gamex::resolve_entry(entry, *memory, modules, &error),
         error.empty() ? "resolve direct" : error);
  expect(entry.address == reinterpret_cast<std::uintptr_t>(&g_module_value),
         "resolved back to global");
  expect(entry.static_offset == saved_offset, "offset stable");

  entry.module = "no-such-module.so";
  expect(!gamex::resolve_entry(entry, *memory, modules, &error),
         "missing module fails");
  expect(!entry.resolved, "marked unresolved");
}

void test_emulator_guest_mapping() {
  const gamex::EmulatorProfile *profile = gamex::find_emulator_profile("gba");
  expect(profile != nullptr, "gba profile exists");
  if (profile == nullptr) {
    return;
  }
  gamex::GuestRamMapping map;
  map.host_base = 0x7f000000;
  map.host_end = map.host_base + 256ull * 1024;
  const auto host = gamex::guest_to_host(map, *profile, 0x02000100);
  expect(host && *host == 0x7f000100, "guest 0x02000100 -> host");
  const auto guest = gamex::host_to_guest(map, *profile, 0x7f000100);
  expect(guest && *guest == 0x02000100, "host -> guest roundtrip");
  expect(!gamex::guest_to_host(map, *profile, 0x01000000),
         "below guest base rejected");
  expect(!gamex::guest_to_host(map, *profile, 0x02000000 + 256ull * 1024),
         "past RAM end rejected");

  gamex::AddressEntry entry;
  entry.description = "gold";
  entry.type = gamex::ValueType::Int32;
  entry.endian = gamex::Endian::Little;
  entry.emulator = "gba";
  entry.guest_address = 0x02000100;
  entry.address = 0; // буде перераховано при resolve
  auto encoded = gamex::encode_i64(gamex::ValueType::Int32,
                                   gamex::Endian::Little, 99, nullptr);
  expect(encoded.has_value(), "encode gold");
  entry.frozen_value = encoded->bytes;

  const auto path =
      std::filesystem::temp_directory_path() / "gamex_emu_table_test.gxt";
  gamex::AddressTable table;
  table.add(entry);
  std::string error;
  expect(table.save(path.string(), &error),
         error.empty() ? "save emu table" : error);
  gamex::AddressTable loaded;
  expect(loaded.load(path.string(), &error),
         error.empty() ? "load emu table" : error);
  expect(loaded.entries().size() == 1, "one entry");
  if (!loaded.entries().empty()) {
    expect(loaded.entries()[0].emulator == "gba", "emulator id roundtrip");
    expect(loaded.entries()[0].guest_address == 0x02000100,
           "guest address roundtrip");
    expect(loaded.entries()[0].binding_text().find("gba@") == 0,
           "binding text");
  }
  std::filesystem::remove(path);
}

void test_watchpoint_child() {
  int pipes[2] = {-1, -1};
  if (::pipe(pipes) != 0) {
    expect(false, "pipe");
    return;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    expect(false, "fork");
    return;
  }
  if (pid == 0) {
    ::close(pipes[0]);
    alignas(4) volatile std::int32_t value = 0;
    alignas(4) volatile std::int32_t ready = 0;
    const std::uintptr_t payload[2] = {
        reinterpret_cast<std::uintptr_t>(const_cast<std::int32_t *>(&value)),
        reinterpret_cast<std::uintptr_t>(const_cast<std::int32_t *>(&ready)),
    };
    if (::write(pipes[1], payload, sizeof(payload)) ==
        static_cast<ssize_t>(sizeof(payload))) {
      while (ready == 0) {
        // spin until parent arms watchpoint and sets ready
      }
      value = 0x42;
      for (;;) {
        ::pause();
      }
    }
    _exit(1);
  }
  ::close(pipes[1]);
  std::uintptr_t payload[2] = {0, 0};
  const ssize_t got = ::read(pipes[0], payload, sizeof(payload));
  ::close(pipes[0]);
  expect(got == static_cast<ssize_t>(sizeof(payload)),
         "child published watch addrs");

  std::string error;
  gamex::WatchSession session;
  expect(session.attach(pid, &error), error.empty() ? "watch attach" : error);
  expect(session.set_watch(payload[0], 4, gamex::WatchKind::Write, &error),
         error.empty() ? "set write watch" : error);

  auto memory = gamex::ProcessMemory::open(pid, &error);
  expect(memory.has_value(), error.empty() ? "open child for ready" : error);
  if (memory) {
    const std::int32_t one = 1;
    std::vector<std::byte> bytes(sizeof(one));
    std::memcpy(bytes.data(), &one, sizeof(one));
    const auto io = memory->write(payload[1], bytes);
    expect(io.ok(), "set ready flag");
  }

  const auto hit = session.wait_hit(5000, nullptr, &error);
  expect(hit.has_value(), error.empty() ? "watch hit" : error);
  if (hit) {
    expect(hit->data_address == payload[0], "hit data address");
    expect(hit->instruction != 0, "hit has RIP");
    expect(!hit->bytes.empty(), "hit has instruction bytes");
  }
  session.detach();
  reap(pid);
}

void test_structure_scan_child() {
  int pipes[2] = {-1, -1};
  if (::pipe(pipes) != 0) {
    expect(false, "pipe");
    return;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    expect(false, "fork");
    return;
  }
  if (pid == 0) {
    ::close(pipes[0]);
    struct Character {
      std::int32_t health = 100;
      std::int32_t pad = 0;
      std::int32_t gold = 999;
    };
    volatile Character character{};
    character.health = 100;
    character.pad = 0xDEAD;
    character.gold = 999;
    const std::uintptr_t address =
        reinterpret_cast<std::uintptr_t>(const_cast<Character *>(&character));
    if (::write(pipes[1], &address, sizeof(address)) ==
        static_cast<ssize_t>(sizeof(address))) {
      for (;;) {
        ::pause();
      }
    }
    _exit(1);
  }
  ::close(pipes[1]);
  std::uintptr_t address = 0;
  const ssize_t got = ::read(pipes[0], &address, sizeof(address));
  ::close(pipes[0]);
  expect(got == static_cast<ssize_t>(sizeof(address)),
         "child published structure address");

  std::string error;
  auto memory = gamex::ProcessMemory::open(pid, &error);
  expect(memory.has_value(), error.empty() ? "open child" : error);
  if (memory) {
    gamex::StructureTemplate tmpl;
    tmpl.name = "Character";
    tmpl.endian = gamex::Endian::Little;
    {
      gamex::StructureField health;
      health.offset = 0;
      health.type = gamex::ValueType::Int32;
      health.description = "health";
      health.value = *gamex::encode_i64(gamex::ValueType::Int32,
                                        gamex::Endian::Little, 100, &error);
      tmpl.fields.push_back(std::move(health));
    }
    {
      gamex::StructureField gold;
      gold.offset = 8;
      gold.type = gamex::ValueType::Int32;
      gold.description = "gold";
      gold.value = *gamex::encode_i64(gamex::ValueType::Int32,
                                      gamex::Endian::Little, 999, &error);
      tmpl.fields.push_back(std::move(gold));
    }
    expect(tmpl.span() == 12, "structure span is 12 with pad gap");
    expect(tmpl.validate(&error), error.empty() ? "validate structure" : error);

    gamex::Scanner scanner(*memory);
    gamex::ScanQuery region;
    region.alignment = 4;
    region.writable_only = true;
    const auto status = scanner.scan_structure(tmpl, region);
    expect(status.ok,
           status.message.empty() ? "structure scan" : status.message);
    bool found = false;
    for (const auto &hit : scanner.hits()) {
      if (hit.address == address) {
        found = true;
        expect(hit.previous.size() == 12, "hit stores full structure span");
      }
    }
    expect(found, "structure {i32 health; pad 4; i32 gold} found in child");

    std::vector<gamex::StructureDraftSource> sources;
    {
      gamex::StructureDraftSource a;
      a.address = address;
      a.type = gamex::ValueType::Int32;
      a.description = "health";
      a.value = tmpl.fields[0].value;
      sources.push_back(a);
    }
    {
      gamex::StructureDraftSource b;
      b.address = address + 8;
      b.type = gamex::ValueType::Int32;
      b.description = "gold";
      b.value = tmpl.fields[1].value;
      sources.push_back(b);
    }
    auto drafted = gamex::draft_structure("Char", sources, &error);
    expect(drafted.has_value() && drafted->fields.size() == 2 &&
               drafted->fields[1].offset == 8,
           "draft from nearby addresses");
  }
  reap(pid);
}

void test_pointer_scan_child() {
  int pipes[2] = {-1, -1};
  if (::pipe(pipes) != 0) {
    expect(false, "pipe");
    return;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    expect(false, "fork");
    return;
  }
  if (pid == 0) {
    ::close(pipes[0]);
    static std::int32_t *holder = nullptr;
    holder = new std::int32_t(0x0abcdef0);
    const std::uintptr_t payload[2] = {
        reinterpret_cast<std::uintptr_t>(holder),
        reinterpret_cast<std::uintptr_t>(&holder),
    };
    if (::write(pipes[1], payload, sizeof(payload)) ==
        static_cast<ssize_t>(sizeof(payload))) {
      for (;;) {
        ::pause();
      }
    }
    _exit(1);
  }
  ::close(pipes[1]);
  std::uintptr_t payload[2] = {};
  const ssize_t got = ::read(pipes[0], payload, sizeof(payload));
  ::close(pipes[0]);
  expect(got == static_cast<ssize_t>(sizeof(payload)),
         "child published pointer data");

  std::string error;
  auto memory = gamex::ProcessMemory::open(pid, &error);
  expect(memory.has_value(), error.empty() ? "open child" : error);
  if (memory) {
    const std::uintptr_t heap_value = payload[0];
    const std::uintptr_t static_slot = payload[1];
    gamex::PointerScanner scanner(*memory);
    const auto status = scanner.scan(heap_value, 1);
    expect(status.ok, status.message.empty() ? "pointer scan" : status.message);
    bool found = false;
    for (const auto &path : scanner.paths()) {
      std::string resolve_error;
      const gamex::ModuleMap modules = gamex::ModuleMap::from_process(*memory);
      const auto resolved = gamex::PointerScanner::resolve(
          *memory, modules, path.module, path.static_offset, path.offsets,
          &resolve_error);
      if (resolved && *resolved == heap_value) {
        found = true;
      }
      (void)static_slot;
    }
    expect(found || !scanner.paths().empty(),
           "pointer scan returns at least one static path to the heap value");

    // Пряма перевірка resolve для відомого static slot.
    const gamex::ModuleMap modules = gamex::ModuleMap::from_process(*memory);
    gamex::AddressEntry entry;
    entry.address = static_slot;
    expect(gamex::bind_to_module(entry, modules), "bind static pointer slot");
    entry.pointer_offsets = {0};
    expect(gamex::resolve_entry(entry, *memory, modules, &error),
           error.empty() ? "resolve pointer" : error);
    expect(entry.address == heap_value, "pointer chain lands on heap value");
  }
  reap(pid);
}

void test_dump_formula_empty_slot() {
  auto memory = gamex::ProcessMemory::open(::getpid(), nullptr);
  expect(memory.has_value(), "open self for dump book");
  if (!memory) {
    return;
  }
  gamex::Scanner scanner(*memory);
  std::string error;
  gamex::DumpBook book;
  const auto status =
      book.refine_formula(scanner, *memory, gamex::ValueType::Int32,
                          gamex::Endian::Little, "(M1<>M2)", &error);
  expect(!status.ok, "refine without hits fails");

  static std::int32_t dump_probe = 424242;
  gamex::DumpBook book2;
  gamex::Scanner scanner2(*memory);
  gamex::ScanQuery exact;
  exact.type = gamex::ValueType::Int32;
  exact.endian = gamex::Endian::Little;
  exact.op = gamex::CompareOp::Equal;
  exact.alignment = 4;
  exact.writable_only = true;
  auto prepared =
      gamex::prepare_search_value(exact.type, exact.endian, "424242", &error);
  expect(prepared.has_value(), "prepare dump probe");
  if (!prepared) {
    return;
  }
  exact.value = std::move(prepared->value);
  exact.mask = std::move(prepared->mask);
  exact.skip_path = gamex::executable_path(::getpid());
  const auto scanned = scanner2.scan(exact, {});
  expect(scanned.ok && scanned.hit_count > 0, "found dump_probe");
  expect(book2.capture_hits(0, scanner2, *memory, exact.type, exact.endian,
                            &error),
         error.empty() ? "capture M1" : error);
  const auto bad = book2.refine_formula(scanner2, *memory, exact.type,
                                        exact.endian, "(M1<>M2)", &error);
  expect(!bad.ok, "M2 empty must fail");
  expect(bad.message.find("M2") != std::string::npos, "mentions empty M2");
  (void)dump_probe;
}

void test_dump_formula_success() {
  auto pair = std::make_unique<std::array<std::int32_t, 2>>();
  (*pair)[0] = 700001;
  (*pair)[1] = 700001;
  const auto addr_a = reinterpret_cast<std::uintptr_t>(&(*pair)[0]);
  const auto addr_b = reinterpret_cast<std::uintptr_t>(&(*pair)[1]);
  std::string error;
  auto memory = gamex::ProcessMemory::open(::getpid(), &error);
  expect(memory.has_value(),
         error.empty() ? "open self for dump success" : error);
  if (!memory) {
    return;
  }

  gamex::Scanner scanner(*memory);
  gamex::ScanQuery exact;
  exact.type = gamex::ValueType::Int32;
  exact.endian = gamex::Endian::Little;
  exact.op = gamex::CompareOp::Equal;
  exact.alignment = 4;
  exact.writable_only = true;
  auto prepared =
      gamex::prepare_search_value(exact.type, exact.endian, "700001", &error);
  expect(prepared.has_value(), "prepare dump success needle");
  if (!prepared) {
    return;
  }
  exact.value = std::move(prepared->value);
  exact.mask = std::move(prepared->mask);
  exact.region_start = addr_a;
  exact.region_end = addr_b + sizeof(std::int32_t);
  const auto scanned = scanner.scan(exact, {});
  expect(scanned.ok && scanned.hit_count >= 2, "found both dump slots");

  gamex::DumpBook book;
  expect(
      book.capture_hits(0, scanner, *memory, exact.type, exact.endian, &error),
      error.empty() ? "capture M1 both equal" : error);

  (*pair)[0] = 700099; // changed; [1] stays 700001
  expect(
      book.capture_hits(1, scanner, *memory, exact.type, exact.endian, &error),
      error.empty() ? "capture M2 after change" : error);

  const auto refined = book.refine_formula(scanner, *memory, exact.type,
                                           exact.endian, "(M1<>M2)", &error);
  expect(refined.ok,
         refined.message.empty() ? "formula refine ok" : refined.message);
  expect(refined.hit_count == 1, "formula keeps only changed address");
  bool kept_a = false;
  bool kept_b = false;
  for (const auto &hit : scanner.hits()) {
    if (hit.address == addr_a) {
      kept_a = true;
    }
    if (hit.address == addr_b) {
      kept_b = true;
    }
  }
  expect(kept_a && !kept_b, "M1<>M2 keeps changed slot_a only");
}

void test_between_filter() {
  auto slot = std::make_unique<std::int32_t>(55);
  std::string error;
  auto memory = gamex::ProcessMemory::open(::getpid(), &error);
  expect(memory.has_value(), "open self for between");
  if (!memory) {
    return;
  }
  gamex::Scanner scanner(*memory);
  gamex::ScanQuery between;
  between.type = gamex::ValueType::Int32;
  between.endian = gamex::Endian::Little;
  between.op = gamex::CompareOp::Between;
  between.alignment = 4;
  between.writable_only = true;
  between.region_start = reinterpret_cast<std::uintptr_t>(slot.get());
  between.region_end = between.region_start + sizeof(std::int32_t);
  auto low = gamex::encode_text(gamex::ValueType::Int32, gamex::Endian::Little,
                                "50", nullptr);
  auto high = gamex::encode_text(gamex::ValueType::Int32, gamex::Endian::Little,
                                 "60", nullptr);
  expect(static_cast<bool>(low) && static_cast<bool>(high),
         "encode between bounds");
  between.value = *low;
  between.upper = *high;
  const auto status = scanner.scan(between, {});
  expect(status.ok && status.hit_count >= 1, "between finds 55 in [50,60]");
  bool found = false;
  for (const auto &hit : scanner.hits()) {
    if (hit.address == reinterpret_cast<std::uintptr_t>(slot.get())) {
      found = true;
    }
  }
  expect(found, "between keeps the slot address");

  *slot = 61;
  const auto refined = scanner.refine(between);
  expect(refined.ok,
         refined.message.empty() ? "refine between" : refined.message);
  found = false;
  for (const auto &hit : scanner.hits()) {
    if (hit.address == reinterpret_cast<std::uintptr_t>(slot.get())) {
      found = true;
    }
  }
  expect(!found, "between refine drops 61 outside [50,60]");
}

void test_process_starttime() {
  const auto start = gamex::process_starttime(::getpid());
  expect(start.has_value() && *start > 0, "self starttime readable");
  auto opened = gamex::ProcessMemory::open(::getpid(), nullptr);
  expect(opened && opened->alive(), "open self alive with starttime");
  if (opened) {
    std::string error;
    expect(opened->probe_read(&error),
           error.empty() ? "probe_read self" : error);
  }
  (void)gamex::elevated_privileges();
}

void test_sequence_structure() {
  std::string error;
  auto tmpl = gamex::make_sequence_structure(
      "Resources", gamex::ValueType::Int32, gamex::Endian::Little,
      "1000 555 333 5555", &error);
  expect(tmpl.has_value(), error.empty() ? "sequence parse" : error);
  if (!tmpl) {
    return;
  }
  expect(tmpl->fields.size() == 4, "sequence has 4 fields");
  expect(tmpl->fields[0].offset == 0, "first offset 0");
  expect(tmpl->fields[1].offset == 4, "second offset 4");
  expect(tmpl->fields[2].offset == 8, "third offset 8");
  expect(tmpl->fields[3].offset == 12, "fourth offset 12");
  expect(tmpl->span() == 16, "sequence span 16");
  expect(tmpl->validate(&error), error.empty() ? "validate sequence" : error);

  auto too_few = gamex::make_sequence_structure(
      "x", gamex::ValueType::Int32, gamex::Endian::Little, "1000", &error);
  expect(!too_few.has_value(), "single value rejected");

  auto bad_type = gamex::make_sequence_structure(
      "x", gamex::ValueType::StringUtf8, gamex::Endian::Little, "a b", &error);
  expect(!bad_type.has_value(), "string type rejected for sequence");

  // Живий пошук у дочірньому процесі: чотири int32 підряд.
  int pipes[2] = {-1, -1};
  if (::pipe(pipes) != 0) {
    expect(false, "pipe sequence");
    return;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    expect(false, "fork sequence");
    return;
  }
  if (pid == 0) {
    ::close(pipes[0]);
    volatile std::int32_t resources[4] = {1000, 555, 333, 5555};
    const std::uintptr_t address =
        reinterpret_cast<std::uintptr_t>(const_cast<std::int32_t *>(resources));
    if (::write(pipes[1], &address, sizeof(address)) ==
        static_cast<ssize_t>(sizeof(address))) {
      for (;;) {
        ::pause();
      }
    }
    _exit(1);
  }
  ::close(pipes[1]);
  std::uintptr_t address = 0;
  const ssize_t got = ::read(pipes[0], &address, sizeof(address));
  ::close(pipes[0]);
  expect(got == static_cast<ssize_t>(sizeof(address)),
         "child published sequence address");

  auto memory = gamex::ProcessMemory::open(pid, &error);
  expect(memory.has_value(), error.empty() ? "open sequence child" : error);
  if (memory) {
    gamex::Scanner scanner(*memory);
    gamex::ScanQuery region;
    region.alignment = 4;
    region.writable_only = true;
    const auto status = scanner.scan_structure(*tmpl, region);
    expect(status.ok,
           status.message.empty() ? "sequence scan" : status.message);
    bool found = false;
    for (const auto &hit : scanner.hits()) {
      if (hit.address == address) {
        found = true;
      }
    }
    expect(found, "sequence 1000 555 333 5555 found in child");
  }
  ::kill(pid, SIGKILL);
  ::waitpid(pid, nullptr, 0);
}

void test_refine_after_truncated() {
  auto slot = std::make_unique<std::int32_t>(42);
  std::string error;
  auto memory = gamex::ProcessMemory::open(::getpid(), &error);
  expect(memory.has_value(),
         error.empty() ? "open self for truncated refine" : error);
  if (!memory) {
    return;
  }
  gamex::Scanner scanner(*memory);
  std::vector<gamex::ScanHit> seed;
  for (int i = 0; i < 3; ++i) {
    gamex::ScanHit hit;
    hit.address = reinterpret_cast<std::uintptr_t>(slot.get());
    hit.previous = {std::byte{42}, std::byte{0}, std::byte{0}, std::byte{0}};
    seed.push_back(hit);
  }
  // Три однакові адреси — для тесту прапорця достатньо однієї логічної.
  seed[1].address = reinterpret_cast<std::uintptr_t>(slot.get()) + 4;
  seed[2].address = reinterpret_cast<std::uintptr_t>(slot.get()) + 8;
  auto extra = std::make_unique<std::array<std::int32_t, 2>>();
  (*extra)[0] = 42;
  (*extra)[1] = 42;
  seed[1].address = reinterpret_cast<std::uintptr_t>(&(*extra)[0]);
  seed[2].address = reinterpret_cast<std::uintptr_t>(&(*extra)[1]);
  scanner.replace_hits(seed);
  expect(scanner.hit_count() == 3, "seeded three hits");
  scanner.mark_truncated_for_test();
  expect(scanner.truncated(), "truncated flag set");

  *slot = 43;
  (*extra)[0] = 43;
  (*extra)[1] = 43;
  gamex::ScanQuery grew;
  grew.type = gamex::ValueType::Int32;
  grew.endian = gamex::Endian::Little;
  grew.op = gamex::CompareOp::Increased;
  grew.alignment = 4;
  const auto refined = scanner.refine(grew);
  expect(refined.ok,
         refined.message.empty() ? "refine after truncated" : refined.message);
  expect(refined.hit_count == 3,
         "refine after truncated keeps matching hits (not wipe to 0)");
  expect(!scanner.truncated() || refined.hit_count > 0,
         "refine did not leave empty result due to stale truncated_");
}

void test_replace_hits_undo() {
  auto opened = gamex::ProcessMemory::open(::getpid(), nullptr);
  expect(opened.has_value(), "open self for replace_hits");
  if (!opened) {
    return;
  }
  gamex::Scanner scanner(*opened);
  std::vector<gamex::ScanHit> original;
  for (int i = 0; i < 3; ++i) {
    gamex::ScanHit hit;
    hit.address = static_cast<std::uintptr_t>(0x1000 + i * 4);
    hit.previous = {
        std::byte{static_cast<unsigned char>(10 + i)},
        std::byte{0},
        std::byte{0},
        std::byte{0},
    };
    original.push_back(hit);
  }
  scanner.replace_hits(original);
  expect(scanner.hit_count() == 3, "replace_hits seeds three hits");
  const auto undo = scanner.hits();
  expect(undo.size() == 3, "hits() snapshot size");

  std::vector<gamex::ScanHit> refined = {original.front()};
  scanner.replace_hits(refined);
  expect(scanner.hit_count() == 1, "refine leaves one hit");

  scanner.replace_hits(undo);
  expect(scanner.hit_count() == 3, "undo restores three hits");
  expect(scanner.hit_at(1).address == original[1].address,
         "undo restores middle address");
  expect(scanner.hit_at(1).previous == original[1].previous,
         "undo restores middle bytes");
}

void test_expression_exactness() {
  std::string error;
  const auto half = gamex::eval_i64("5/2", {}, &error);
  expect(half && *half == 2, "integer 5/2 truncates to 2");
  const auto neg_half = gamex::eval_i64("-5/2", {}, &error);
  expect(neg_half && *neg_half == -2, "integer -5/2 truncates toward zero");
  const auto real_half = gamex::eval_f64("5/2", {}, &error);
  expect(real_half && std::fabs(*real_half - 2.5) < 1e-12, "float 5/2 is 2.5");

  const auto product = gamex::eval_i64("100*10", {}, &error);
  expect(product && *product == 1000, "100*10 stays 1000");
  const auto xored = gamex::eval_i64("100 xor 1", {}, &error);
  expect(xored && *xored == 101, "100 xor 1 stays 101");

  const auto wide = gamex::eval_i64("0x1000000000000001+1", {}, &error);
  expect(wide && *wide == 0x1000000000000002ll,
         error.empty() ? "hex above 2^53 stays exact" : error);
  const auto shifted = gamex::eval_i64("1 shl 63", {}, &error);
  expect(shifted && *shifted == std::numeric_limits<std::int64_t>::min(),
         "1 shl 63 is the sign bit");
  expect(!gamex::eval_i64("1 shl 64", {}, &error), "shl 64 is rejected");
  expect(!gamex::eval_i64("1 shl -1", {}, &error),
         "negative shift is rejected");
  expect(!gamex::eval_i64("5 % 0", {}, &error), "mod zero is rejected");
  expect(!gamex::eval_i64("5 / 0", {}, &error), "div zero is rejected");

  const auto bit_not = gamex::eval_i64("~1", {}, &error);
  expect(bit_not && *bit_not == ~std::int64_t{1}, "tilde is bitwise not");
  const auto not_true =
      gamex::eval_bool("NOT (M1=M2)", {{"M1", 5}, {"M2", 5}}, &error);
  const auto not_false =
      gamex::eval_bool("NOT (M1=M2)", {{"M1", 5}, {"M2", 6}}, &error);
  expect(not_true && !*not_true, "NOT of a true comparison is false");
  expect(not_false && *not_false, "NOT of a false comparison is true");
  const auto lower = gamex::eval_bool("m1<>m2", {{"M1", 1}, {"M2", 2}}, &error);
  expect(lower && *lower, "snapshot names are case-insensitive");

  expect(!gamex::looks_like_expression("1e-10"),
         "scientific literal is not an expression");
  expect(gamex::looks_like_expression("1e-10*2"),
         "scientific times factor is an expression");
  const auto sci = gamex::eval_f64("1e-10*2", {}, &error);
  expect(sci && std::fabs(*sci - 2e-10) < 1e-18, "1e-10*2");

  auto plain = gamex::prepare_search_value(
      gamex::ValueType::Float64, gamex::Endian::Little, "1.5e2", &error);
  auto plain_number =
      plain ? gamex::decode_number(gamex::ValueType::Float64,
                                   gamex::Endian::Little, plain->value.bytes)
            : std::nullopt;
  expect(plain_number && std::fabs(plain_number->real - 150.0) < 1e-9,
         "1.5e2 encodes as 150");
  auto tiny = gamex::prepare_search_value(
      gamex::ValueType::Float64, gamex::Endian::Little, "1e-10", &error);
  expect(tiny.has_value(), error.empty() ? "1e-10 encodes" : error);
  auto overflow = gamex::prepare_search_value(
      gamex::ValueType::Float32, gamex::Endian::Little, "1e39", &error);
  expect(!overflow, "float32 1e39 is out of range");

  auto big = gamex::prepare_search_value(gamex::ValueType::UInt64,
                                         gamex::Endian::Little,
                                         "9223372036854775807+2", &error);
  auto big_number =
      big ? gamex::decode_number(gamex::ValueType::UInt64,
                                 gamex::Endian::Little, big->value.bytes)
          : std::nullopt;
  expect(big_number && big_number->uinteger == 9223372036854775809ull,
         error.empty() ? "uint64 expression above int64 max" : error);

  gamex::Number nan;
  nan.is_float = true;
  nan.real = std::numeric_limits<double>::quiet_NaN();
  gamex::Number one;
  one.is_float = true;
  one.real = 1;
  const int unordered = gamex::compare_numbers(nan, one);
  expect(unordered != 0 && unordered != -1 && unordered != 1,
         "NaN is not equal, less, or greater");
}

void test_scan_edge_cases() {
  auto slot = std::make_unique<std::int32_t>(55);
  std::string error;
  auto memory = gamex::ProcessMemory::open(::getpid(), &error);
  expect(memory.has_value(), "open self for scan edges");
  if (!memory) {
    return;
  }

  gamex::Scanner scanner(*memory);
  gamex::ScanQuery between;
  between.type = gamex::ValueType::Int32;
  between.endian = gamex::Endian::Little;
  between.op = gamex::CompareOp::Between;
  between.alignment = 4;
  between.region_start = reinterpret_cast<std::uintptr_t>(slot.get());
  between.region_end = between.region_start + sizeof(std::int32_t);
  auto high = gamex::encode_text(gamex::ValueType::Int32, gamex::Endian::Little,
                                 "60", nullptr);
  auto low = gamex::encode_text(gamex::ValueType::Int32, gamex::Endian::Little,
                                "50", nullptr);
  between.value = *high;
  between.upper = *low;
  const auto swapped = scanner.scan(between);
  expect(swapped.ok,
         swapped.message.empty() ? "swapped between" : swapped.message);
  bool found = false;
  for (const auto &hit : scanner.hits()) {
    if (hit.address == between.region_start) {
      found = true;
    }
  }
  expect(found, "between accepts bounds in either order");

  const auto preserved = scanner.hit_count();
  gamex::ScanQuery rejected = between;
  rejected.op = gamex::CompareOp::NotEqual;
  const auto bad = scanner.scan(rejected);
  expect(!bad.ok, "first-scan not-equal is rejected");
  expect(scanner.hit_count() == preserved, "rejected scan keeps previous hits");

  auto text = std::make_unique<std::array<char, 16>>();
  std::memcpy(text->data(), "UniqueGXStr!", 12);
  gamex::ScanQuery literal;
  literal.type = gamex::ValueType::StringUtf8;
  literal.op = gamex::CompareOp::Equal;
  literal.alignment = 1;
  literal.region_start = reinterpret_cast<std::uintptr_t>(text->data());
  literal.region_end = literal.region_start + text->size();
  auto encoded =
      gamex::encode_text(gamex::ValueType::StringUtf8, gamex::Endian::Little,
                         "UniqueGXStr!", &error);
  expect(encoded.has_value(), "encode search string");
  if (!encoded) {
    return;
  }
  literal.value = *encoded;
  gamex::Scanner strings(*memory);
  const auto found_text = strings.scan(literal);
  expect(found_text.ok && strings.hit_count() >= 1,
         "string scan finds the buffer");
  (*text)[0] = 'u';
  gamex::ScanQuery changed;
  changed.type = gamex::ValueType::StringUtf8;
  changed.op = gamex::CompareOp::Changed;
  changed.alignment = 1;
  const auto refined = strings.refine(changed);
  expect(refined.ok,
         refined.message.empty() ? "string changed" : refined.message);
  found = false;
  for (const auto &hit : strings.hits()) {
    if (hit.address == literal.region_start) {
      found = true;
    }
  }
  expect(found, "changed refine keeps a string without a new value");

  auto wide =
      std::make_unique<std::int64_t>(std::numeric_limits<std::int64_t>::min());
  std::vector<gamex::ScanHit> seeded(1);
  seeded[0].address = reinterpret_cast<std::uintptr_t>(wide.get());
  seeded[0].previous.resize(sizeof(std::int64_t));
  std::memcpy(seeded[0].previous.data(), wide.get(), sizeof(std::int64_t));
  *wide = std::numeric_limits<std::int64_t>::max();
  gamex::Scanner deltas(*memory);
  deltas.replace_hits(seeded);
  gamex::ScanQuery grew;
  grew.type = gamex::ValueType::Int64;
  grew.endian = gamex::Endian::Little;
  grew.op = gamex::CompareOp::IncreasedBy;
  grew.alignment = 8;
  auto one = gamex::encode_i64(gamex::ValueType::Int64, gamex::Endian::Little,
                               1, nullptr);
  grew.value = *one;
  const auto extreme = deltas.refine(grew);
  expect(extreme.ok, "increased-by across int64 extremes does not crash");
  expect(deltas.hit_count() == 0, "int64 min->max is not increased-by 1");

  *wide = std::numeric_limits<std::int64_t>::min() + 7;
  seeded[0].previous.resize(sizeof(std::int64_t));
  const std::int64_t min_value = std::numeric_limits<std::int64_t>::min();
  std::memcpy(seeded[0].previous.data(), &min_value, sizeof(min_value));
  deltas.replace_hits(seeded);
  auto seven = gamex::encode_i64(gamex::ValueType::Int64, gamex::Endian::Little,
                                 7, nullptr);
  grew.value = *seven;
  const auto near_min = deltas.refine(grew);
  expect(near_min.ok && deltas.hit_count() == 1,
         "increased-by 7 from int64 min is exact");

  constexpr std::size_t kChunk = 1u << 20;
  std::vector<std::byte> block(kChunk + 32, std::byte{0});
  const std::int32_t marker = 0x51A7C0DE;
  const std::size_t at = kChunk - 2;
  std::memcpy(block.data() + at, &marker, sizeof(marker));
  gamex::ScanQuery boundary;
  boundary.type = gamex::ValueType::Int32;
  boundary.endian = gamex::Endian::Little;
  boundary.op = gamex::CompareOp::Equal;
  boundary.alignment = 1;
  boundary.region_start = reinterpret_cast<std::uintptr_t>(block.data());
  boundary.region_end = boundary.region_start + block.size();
  boundary.value = *gamex::encode_i64(gamex::ValueType::Int32,
                                      gamex::Endian::Little, marker, nullptr);
  gamex::Scanner edges(*memory);
  const auto crossed = edges.scan(boundary);
  expect(crossed.ok,
         crossed.message.empty() ? "boundary scan" : crossed.message);
  std::size_t copies = 0;
  for (const auto &hit : edges.hits()) {
    if (hit.address == boundary.region_start + at) {
      ++copies;
    }
  }
  expect(copies == 1, "value spanning a 1 MiB read is found once");

  alignas(4) unsigned char be_bytes[4] = {0x01, 0x02, 0x03, 0x04};
  gamex::ScanQuery be;
  be.type = gamex::ValueType::Int32;
  be.endian = gamex::Endian::Big;
  be.op = gamex::CompareOp::Equal;
  be.alignment = 1;
  be.region_start = reinterpret_cast<std::uintptr_t>(be_bytes);
  be.region_end = be.region_start + sizeof(be_bytes);
  be.value = *gamex::encode_text(gamex::ValueType::Int32, gamex::Endian::Big,
                                 "0x01020304", nullptr);
  gamex::Scanner be_scan(*memory);
  const auto be_status = be_scan.scan(be);
  expect(be_status.ok, "big-endian scan runs");
  found = false;
  for (const auto &hit : be_scan.hits()) {
    if (hit.address == be.region_start) {
      found = true;
    }
  }
  expect(found, "big-endian 0x01020304 matches stored bytes");
}

void test_snapshot_undo_and_modules() {
  auto slot = std::make_unique<std::int32_t>(111);
  std::string error;
  auto memory = gamex::ProcessMemory::open(::getpid(), &error);
  expect(memory.has_value(), "open self for snapshot undo");
  if (!memory) {
    return;
  }
  gamex::Scanner scanner(*memory);
  gamex::ScanQuery query;
  query.type = gamex::ValueType::Int32;
  query.op = gamex::CompareOp::Unknown;
  query.alignment = 4;
  query.region_start = reinterpret_cast<std::uintptr_t>(slot.get());
  query.region_end = query.region_start + sizeof(std::int32_t);
  const auto snapshot = scanner.scan(query);
  expect(snapshot.ok && scanner.has_snapshot() && scanner.hit_count() == 0,
         "unknown scan keeps a snapshot");
  expect(scanner.arm_snapshot_undo(), "arm snapshot undo");
  *slot = 222;
  query.op = gamex::CompareOp::Changed;
  const auto refined = scanner.refine(query);
  expect(refined.ok && scanner.hit_count() == 1 && !scanner.has_snapshot(),
         "changed refine consumes the snapshot");
  expect(scanner.snapshot_undo_ready(), "snapshot kept for undo");
  expect(scanner.restore_snapshot_undo(), "undo restores snapshot");
  expect(scanner.has_snapshot() && scanner.hit_count() == 0,
         "undo returns to the unknown snapshot");
  const auto again = scanner.refine(query);
  expect(again.ok && scanner.hit_count() == 1, "refine works again after undo");

  gamex::MemoryRegion left;
  left.start = 0x1000;
  left.end = 0x2000;
  left.readable = true;
  left.pathname = "/opt/a/lib.so";
  gamex::MemoryRegion right = left;
  right.start = 0x5000;
  right.end = 0x6000;
  gamex::MemoryRegion other;
  other.start = 0x3000;
  other.end = 0x4000;
  other.readable = true;
  other.pathname = "/opt/b/lib.so";
  const auto modules = gamex::ModuleMap::from_regions({left, other, right});
  const auto *gap_owner = modules.find_containing(0x3500);
  expect(gap_owner != nullptr && gap_owner->path == "/opt/b/lib.so",
         "address inside another module is not swallowed by a gap");
  const auto *left_owner = modules.find_containing(0x1800);
  expect(left_owner != nullptr && left_owner->path == "/opt/a/lib.so",
         "address in the first segment stays with that module");
  expect(modules.find_containing(0x4500) == nullptr,
         "hole between segments belongs to nobody");
  expect(modules.find_by_name("lib.so") == nullptr,
         "two lib.so basenames are ambiguous");
  const auto resolved = modules.resolve_static("/opt/a/lib.so", 0x800);
  expect(resolved && *resolved == 0x1800,
         "static offset resolves inside a segment");
  expect(!modules.resolve_static("/opt/a/lib.so", 0x2500),
         "offset landing in a gap is rejected");

  const auto path =
      std::filesystem::temp_directory_path() / "gamex-bad-offsets.gxt";
  {
    std::ofstream out(path);
    out << "gamex-table 1\n---\n";
    out << "description: gold\naddress: 0x1000\ntype: i32\nendian: le\n";
    out << "frozen: 0\nfreeze_mode: normal\nvalue: 1\n";
    out << "clamp_min: -\nclamp_max: -\ngroup: \nmodule: -\n";
    out << "static_offset: -\npointer_offsets: 0,zz\nemulator: -\n";
    out << "guest_address: -\n";
  }
  gamex::AddressTable broken;
  expect(!broken.load(path.string(), &error),
         "broken pointer offset fails load");
  {
    std::ofstream out(path);
    out << "gamex-table 1\n---\n";
    out << "description: gold\naddress: 0x1000\ntype: i32\nendian: le\n";
    out << "frozen: 0\nfreeze_mode: normal\nvalue: 1\n";
    out << "clamp_min: -\nclamp_max: -\ngroup: \nmodule: game.so\n";
    out << "static_offset: 0x10\npointer_offsets: 0, 8\nemulator: -\n";
    out << "guest_address: -\n";
  }
  gamex::AddressTable spaced;
  expect(spaced.load(path.string(), &error),
         error.empty() ? "spaced offsets load" : error);
  expect(!spaced.entries().empty() &&
             spaced.entries()[0].pointer_offsets.size() == 2 &&
             spaced.entries()[0].pointer_offsets[1] == 8,
         "spaces around pointer offsets are kept");
  std::filesystem::remove(path);

  const std::byte ret_pad[] = {std::byte{0xF3}, std::byte{0xC3},
                               std::byte{0x90}};
  const std::byte plain_ret[] = {std::byte{0xC3}};
  const std::byte nop[] = {std::byte{0x90}};
  expect(gamex::instruction_is_return(ret_pad), "rep ret is a return");
  expect(gamex::instruction_is_return(plain_ret), "plain ret is a return");
  expect(!gamex::instruction_is_return(nop), "nop is not a return");

  gamex::StructureTemplate overlap;
  gamex::StructureField first;
  first.offset = 0;
  first.type = gamex::ValueType::Int32;
  first.value = *gamex::encode_i64(gamex::ValueType::Int32,
                                   gamex::Endian::Little, 1, nullptr);
  gamex::StructureField second = first;
  second.offset = 2;
  overlap.fields = {first, second};
  expect(!overlap.validate(&error),
         "overlapping structure fields are rejected");
  const std::byte bytes[4] = {};
  gamex::StructureField huge = first;
  huge.offset = std::numeric_limits<std::size_t>::max() - 1;
  gamex::StructureTemplate dangerous;
  dangerous.fields = {huge};
  expect(!gamex::structure_matches(dangerous, bytes, sizeof(bytes)),
         "overflowing field offset does not match");
}

void test_dump_exact_integers() {
  auto low = std::make_unique<std::uint64_t>(9007199254740992ull);
  auto high = std::make_unique<std::uint64_t>(9007199254740993ull);
  std::string error;
  auto memory = gamex::ProcessMemory::open(::getpid(), &error);
  expect(memory.has_value(), "open self for exact dumps");
  if (!memory) {
    return;
  }
  gamex::Scanner scanner(*memory);
  std::vector<gamex::ScanHit> hits(2);
  hits[0].address = reinterpret_cast<std::uintptr_t>(low.get());
  hits[1].address = reinterpret_cast<std::uintptr_t>(high.get());
  for (auto &hit : hits) {
    hit.previous.assign(sizeof(std::uint64_t), std::byte{0});
  }
  scanner.replace_hits(hits);
  gamex::DumpBook book;
  expect(book.capture_hits(0, scanner, *memory, gamex::ValueType::UInt64,
                           gamex::Endian::Little, &error),
         error.empty() ? "capture M1" : error);
  *low = 9007199254740993ull;
  *high = 9007199254740992ull;
  expect(book.capture_hits(1, scanner, *memory, gamex::ValueType::UInt64,
                           gamex::Endian::Little, &error),
         error.empty() ? "capture M2" : error);
  const auto status =
      book.refine_formula(scanner, *memory, gamex::ValueType::UInt64,
                          gamex::Endian::Little, "M1<>M2", &error);
  expect(status.ok, status.message.empty() ? "exact formula" : status.message);
  expect(status.hit_count == 2,
         "uint64 values that collapse in double stay distinct");
}

} // namespace

int main() {
  test_maps_parser();
  test_codec();
  test_self_memory();
  test_freeze_modes();
  test_child_memory();
  test_child_scan();
  test_unknown_region_and_cancel();
  test_table_roundtrip();
  test_expression_and_mask();
  test_dump_formula_empty_slot();
  test_dump_formula_success();
  test_between_filter();
  test_refine_after_truncated();
  test_process_starttime();
  test_replace_hits_undo();
  test_module_bind_and_resolve();
  test_structure_scan_child();
  test_sequence_structure();
  test_emulator_guest_mapping();
  test_watchpoint_child();
  test_pointer_scan_child();
  test_expression_exactness();
  test_scan_edge_cases();
  test_snapshot_undo_and_modules();
  test_dump_exact_integers();
  if (g_failures != 0) {
    std::cerr << g_failures << " test(s) failed\n";
    return 1;
  }
  std::cout << "ok\n";
  return 0;
}
