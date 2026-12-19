// Copyright 2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#include "common/startup_profile.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

#if defined(__linux__) || defined(__APPLE__)
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace adastra {
namespace {

uint64_t g_start_us = 0;
uint64_t g_last_us = 0;
int g_enabled = -1;

struct Mark {
  char name[32];
  uint64_t delta_us;
  uint64_t total_us;
  uint64_t fills;
  uint64_t bytes;
  uint64_t read_us;
  bool have_text;
};

constexpr size_t kMaxMarks = 32;
Mark g_marks[kMaxMarks];
size_t g_nmarks = 0;

/* DaveOS private exec-profile counters (demand-paged text fills). */
constexpr long kDaveOsSysExecProfile = 0x1000 + 70;
constexpr long kDaveOsSysExecTouchmap = 0x1000 + 71;

struct TextProfile {
  uint64_t fills;
  uint64_t bytes;
  uint64_t fill_ns;
  uint64_t alloc_ns;
  uint64_t read_ns;
  uint64_t cache_hits;
  uint64_t cache_misses;
};

struct TouchmapHeader {
  uint64_t map_start;
  uint64_t map_end;
  uint64_t npages;
  uint64_t nbytes;
};

TextProfile g_last_text{};
bool g_have_text = false;

bool SampleText(TextProfile *out) {
#if defined(__linux__) && defined(__aarch64__)
  long rc = syscall(kDaveOsSysExecProfile, out, sizeof(*out), 0L);
  return rc == 0;
#else
  (void)out;
  return false;
#endif
}

void DumpTouchmap() {
#if defined(__linux__) && defined(__aarch64__)
  /* Header + bitmap for a 64MiB mapping is under 3KiB. */
  constexpr size_t kCap = 8192;
  std::vector<uint8_t> buf(kCap);
  long n = syscall(kDaveOsSysExecTouchmap, buf.data(), static_cast<long>(kCap));
  if (n < static_cast<long>(sizeof(TouchmapHeader))) {
    return;
  }
  TouchmapHeader hdr{};
  std::memcpy(&hdr, buf.data(), sizeof(hdr));
  if (hdr.nbytes == 0 ||
      static_cast<size_t>(n) != sizeof(hdr) + static_cast<size_t>(hdr.nbytes)) {
    return;
  }
  size_t set = 0;
  const uint8_t *bits = buf.data() + sizeof(hdr);
  for (uint64_t i = 0; i < hdr.npages; ++i) {
    if (bits[i / 8] & static_cast<uint8_t>(1u << (i % 8))) {
      ++set;
    }
  }
  std::fprintf(stderr,
               "adastra: touchmap start=%llu end=%llu npages=%llu set=%zu "
               "bytes=%llu\n",
               static_cast<unsigned long long>(hdr.map_start),
               static_cast<unsigned long long>(hdr.map_end),
               static_cast<unsigned long long>(hdr.npages), set,
               static_cast<unsigned long long>(set * 4096ull));
  /* Hex dump for tools/test_exec_startup.py to persist into etc/. */
  std::fputs("adastra: touchmap_hex=", stderr);
  static constexpr char kHex[] = "0123456789abcdef";
  for (size_t i = 0; i < static_cast<size_t>(n); ++i) {
    unsigned v = buf[i];
    std::fputc(kHex[v >> 4], stderr);
    std::fputc(kHex[v & 0xf], stderr);
  }
  std::fputc('\n', stderr);
#else
  (void)0;
#endif
}

}  // namespace

bool StartupProfileEnabled() {
  if (g_enabled < 0) {
    const char *daveos = std::getenv("DAVEOS_EXEC_PROFILE");
    const char *local = std::getenv("ADASTRA_STARTUP_PROFILE");
    g_enabled = (daveos != nullptr && daveos[0] != '\0') ||
                        (local != nullptr && local[0] != '\0')
                    ? 1
                    : 0;
  }
  return g_enabled != 0;
}

uint64_t StartupNowUs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000 +
         static_cast<uint64_t>(ts.tv_nsec) / 1000;
}

void StartupMark(std::string_view phase) {
  if (!StartupProfileEnabled()) {
    return;
  }
  uint64_t now = StartupNowUs();
  if (g_start_us == 0) {
    g_start_us = now;
    g_last_us = now;
  }
  TextProfile text{};
  bool have_text = SampleText(&text);
  if (g_nmarks < kMaxMarks) {
    Mark &m = g_marks[g_nmarks++];
    size_t n = phase.size();
    if (n >= sizeof(m.name)) {
      n = sizeof(m.name) - 1;
    }
    std::memcpy(m.name, phase.data(), n);
    m.name[n] = '\0';
    m.delta_us = now - g_last_us;
    m.total_us = now - g_start_us;
    m.have_text = have_text && g_have_text;
    if (m.have_text) {
      m.fills = text.fills - g_last_text.fills;
      m.bytes = text.bytes - g_last_text.bytes;
      m.read_us = (text.read_ns - g_last_text.read_ns) / 1000;
    } else {
      m.fills = 0;
      m.bytes = 0;
      m.read_us = 0;
    }
  }
  if (have_text) {
    g_last_text = text;
    g_have_text = true;
  }
  g_last_us = now;
}

void StartupFlushMarks() {
  if (!StartupProfileEnabled() || g_nmarks == 0) {
    return;
  }
  for (size_t i = 0; i < g_nmarks; ++i) {
    const Mark &m = g_marks[i];
    if (m.have_text) {
      std::fprintf(stderr,
                   "adastra: us phase=%s delta=%llu total=%llu fills=%llu "
                   "bytes=%llu read_us=%llu\n",
                   m.name, static_cast<unsigned long long>(m.delta_us),
                   static_cast<unsigned long long>(m.total_us),
                   static_cast<unsigned long long>(m.fills),
                   static_cast<unsigned long long>(m.bytes),
                   static_cast<unsigned long long>(m.read_us));
    } else {
      std::fprintf(stderr, "adastra: us phase=%s delta=%llu total=%llu\n",
                   m.name, static_cast<unsigned long long>(m.delta_us),
                   static_cast<unsigned long long>(m.total_us));
    }
  }
  DumpTouchmap();
  std::fflush(stderr);
  g_nmarks = 0;
}

}  // namespace adastra
