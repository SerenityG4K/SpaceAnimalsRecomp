#!/usr/bin/env python3
"""Exercise the native audio ABI with canonical guest addresses, not host pointers."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

RECOMP = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(RECOMP))
import build  # noqa: E402
import plateforme  # noqa: E402

PROBE = r'''
#include "hle_audio.cpp"
#include <cstdio>
#include <sys/mman.h>

namespace hos {
void logf(const char*, const char*, ...) {}
uint64_t find_export(const std::string&) { return 0; }
bool override_export(const char*, RecompFn) { return false; }
void call_guest(CPUState*, uint64_t) {}
void kernel_signal(KObject*, bool) {}
std::shared_ptr<KObject> kernel_last_created_event() { return {}; }
namespace audio_out {
void start(MixFn) {}
bool active() { return true; }  // Disable timed drain; the probe explicitly drives the mixer.
}
}

int main(int argc, char** argv) {
    using namespace hos;
    static_assert(RECOMP_MEM_OFFSET != 0);
    constexpr uint64_t guest = STACK_BASE + 0x10000;
    auto* bytes = reinterpret_cast<uint8_t*>(guest + RECOMP_MEM_OFFSET);
    if (mmap(bytes, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != bytes) {
        std::fputs("unable to map audio guest backing\n", stderr);
        return 1;
    }
    if (argc != 2) return 2;
    const std::string mode = argv[1];
    CPUState cpu{};
    constexpr uint64_t stream = guest + 0x100;
    if (mode == "name") {
        bytes[13] = 0x7a;
        cpu.x[0] = guest;
        a_device_name(&cpu);
        if (cpu.x[0] || memcmp(bytes, "MainAudioOut", 13) || bytes[13] != 0x7a) return 3;
        a_device_name(&cpu);  // Null output is permitted and write-free.
        return cpu.x[0] != 0;
    }
    if (mode == "format") {
        const uint32_t format[] = {2, 1, 44100, 0};
        memcpy(bytes, format, sizeof format);
        cpu.x[0] = stream;
        cpu.x[4] = guest;
        a_open(&cpu);
        const auto& opened = g_streams.at(stream);
        return cpu.x[0] || opened.fmt != 2 || opened.channels != 1 || opened.rate != 44100;
    }
    if (mode == "start-many") {
        memcpy(bytes, &stream, sizeof stream);
        cpu.x[0] = guest;
        cpu.x[1] = 1;
        a_start_many(&cpu);
        return cpu.x[0] || !g_streams.at(stream).started;
    }
    if (mode == "pcm" || mode == "pcm-null") {
        const float pcm[] = {0.25f, -0.5f};
        memcpy(bytes, pcm, sizeof pcm);
        cpu.x[0] = stream;
        a_start(&cpu);
        cpu.x[0] = stream;
        cpu.x[1] = mode == "pcm" ? guest : 0;
        cpu.x[2] = 1;
        a_write(&cpu);
        if (cpu.x[0] != 1) return 4;
        float out[] = {1.0f, 1.0f};
        mix(out, 1);
        return mode == "pcm" ? (out[0] != 0.25f || out[1] != -0.5f)
                             : (out[0] != 0.0f || out[1] != 0.0f);
    }
    if (mode == "opus") {
        memset(bytes, 0xa5, 0x30);
        cpu.x[0] = stream;
        cpu.x[1] = guest;
        cpu.x[2] = guest + 0x10;
        cpu.x[3] = 3;
        o_enqueue(&cpu);
        uint64_t consumed;
        memcpy(&consumed, bytes, sizeof consumed);
        if (cpu.x[0] || consumed != 3) return 5;
        o_execute(&cpu);  // Default manager (zero) for the probe decoder.
        cpu.x[0] = stream;
        cpu.x[1] = guest;
        cpu.x[2] = guest + 0x10;
        cpu.x[3] = 8;
        o_dequeue(&cpu);
        int32_t frames;
        memcpy(&frames, bytes, sizeof frames);
        const uint8_t silent[8] = {};
        return cpu.x[0] || frames != 2 || memcmp(bytes + 0x10, silent, 8) || bytes[0x18] != 0xa5;
    }
    return 2;
}
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin audio guest-memory offset")
class DarwinHleAudioTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        td = tempfile.TemporaryDirectory()
        cls.addClassCleanup(td.cleanup)
        cls.probe = str(Path(td.name) / "hle_audio_probe")
        cxx = plateforme.clang_cxx_darwin()
        cmd = [cxx, *build.BASE_FLAGS, *plateforme.cible_darwin(cxx), "-O1", "-pthread",
               "-I" + str(RECOMP / "runtime" / "os"), "-x", "c++", "-", "-o", cls.probe]
        result = subprocess.run(cmd, input=PROBE, text=True, capture_output=True, timeout=30)
        if result.returncode:
            raise RuntimeError(f"unable to compile audio probe:\n{result.stderr}")

    def run_probe(self, mode):
        result = subprocess.run([self.probe, mode], env=dict(os.environ, RECOMP_AUDIO_LOG="1"),
                                text=True, capture_output=True, timeout=8)
        self.assertEqual(0, result.returncode, f"{mode}: {result.stderr}")

    def test_name_writes_exact_guest_output(self):
        self.run_probe("name")

    def test_open_reads_guest_stream_format(self):
        self.run_probe("format")

    def test_start_reads_guest_stream_list_without_translating_keys(self):
        self.run_probe("start-many")

    def test_mixer_receives_guest_pcm(self):
        self.run_probe("pcm")

    def test_null_pcm_still_produces_silence(self):
        self.run_probe("pcm-null")

    def test_opus_abi_reads_packet_and_writes_silence_to_guest(self):
        self.run_probe("opus")


if __name__ == "__main__":
    unittest.main()
