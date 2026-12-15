#!/usr/bin/env python3
"""Static Darwin guest-memory boundary drift guards.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_guest_memory_guards.py

Motivation: on Darwin the canonical guest range [0x7000000000,0x8000000000) is not
the host range.  Every dereference of a canonical guest address in native runtime
code must pass through guest_ptr (which applies RECOMP_MEM_OFFSET).  These tests
scan production source, not prose, so reintroducing the old direct casts fails
before the runtime crashes in a much harder-to-diagnose boot path.
"""

import re
import sys
import unittest
from dataclasses import dataclass, field
from pathlib import Path
from typing import Optional, Tuple

HERE = Path(__file__).resolve()
ROOT = HERE.parents[2]
RUNTIME = ROOT / "recomp" / "runtime"

WHY = (
    "canonical guest addresses are not host pointers on Darwin; use guest_ptr<T>(addr) "
    "so RECOMP_MEM_OFFSET is applied. A raw cast compiles cleanly and then corrupts or "
    "crashes memory far from the bad access."
)


def strip_cpp_comments_and_strings(text: str) -> str:
    """Blank C++ comments and string/character literals while preserving offsets."""
    out = list(text)
    n = len(text)

    def blank(start: int, end: int) -> None:
        end = min(end, n)
        for i in range(start, end):
            if out[i] not in "\r\n":
                out[i] = " "

    i = 0
    while i < n:
        if text.startswith("//", i):
            end = text.find("\n", i + 2)
            if end < 0:
                end = n
            blank(i, end)
            i = end
            continue
        if text.startswith("/*", i):
            close = text.find("*/", i + 2)
            end = n if close < 0 else close + 2
            blank(i, end)
            i = end
            continue
        if text.startswith('R"', i):
            open_paren = text.find("(", i + 2)
            if 0 <= open_paren and open_paren - (i + 2) <= 16:
                delimiter = text[i + 2:open_paren]
                terminator = ")" + delimiter + '"'
                close = text.find(terminator, open_paren + 1)
                end = n if close < 0 else close + len(terminator)
                blank(i, end)
                i = end
                continue
        if text[i] in ('"', "'"):
            quote = text[i]
            j = i + 1
            while j < n:
                if text[j] == "\\":
                    j += 2
                    continue
                if text[j] == quote:
                    j += 1
                    break
                j += 1
            blank(i, j)
            i = j
            continue
        i += 1
    return "".join(out)


def compact(text: str) -> str:
    """Remove whitespace so formatting-only changes do not alter mechanism checks."""
    return "".join(text.split())


def braced_scope(text: str, marker: str, label: str) -> str:
    """Return the first brace-balanced body following marker in comment-stripped text."""
    start = text.find(marker)
    if start < 0:
        raise AssertionError(f"{label}: scope marker not found: {marker}")
    open_brace = text.find("{", start)
    if open_brace < 0:
        raise AssertionError(f"{label}: no opening brace after scope marker: {marker}")
    depth = 0
    for i in range(open_brace, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[open_brace:i + 1]
    raise AssertionError(f"{label}: unbalanced braces after scope marker: {marker}")


@dataclass(frozen=True)
class BoundaryRule:
    label: str
    relpath: str
    marker: Optional[str]
    positive: Tuple[str, ...]
    forbidden: Tuple[str, ...]
    forbidden_regex: Tuple[str, ...] = field(default_factory=tuple)

def rule(label, relpath, marker, positive, forbidden=(), forbidden_regex=()):
    if isinstance(positive, str):
        positive = (positive,)
    if isinstance(forbidden, str):
        forbidden = (forbidden,)
    if isinstance(forbidden_regex, str):
        forbidden_regex = (forbidden_regex,)
    return BoundaryRule(label, relpath, marker, tuple(positive), tuple(forbidden), tuple(forbidden_regex))


LOADER = "os/loader.cpp"
KERNEL = "os/kernel.cpp"
IPC = "os/ipc.cpp"
HLE_OS = "os/hle_os.cpp"
HOST_MAIN = "os/host_main.cpp"
SVC_BSD = "os/svc_bsd.cpp"
SVC_FS = "os/svc_fs.cpp"
SVC_AM = "os/svc_am.cpp"
SVC_ACCOUNT = "os/svc_account.cpp"
SVC_MISC = "os/svc_misc.cpp"
SVC_TIME = "os/svc_time.cpp"
SVC_HID = "os/svc_hid.cpp"
HLE_GFX = "os/hle_gfx.cpp"
HLE_AUDIO = "os/hle_audio.cpp"
NVN_CMD = "os/nvn_cmd.cpp"
NVN_EXEC = "os/nvn_exec.cpp"


# C cast of an IPC buffer `.addr` straight into a host pointer type, e.g. `(void*)b.addr` or
# `(const uint8_t*)b.addr` — the raw canonical dereference that boot-crashes on Darwin. The class
# scan is deliberately scoped to expressions that name IPC descriptors in service code: the
# conventional Buf locals `b`, `in` and `out`, plus indexed Request descriptor vectors such as
# `r.c[0].addr` (or `q.x[0].addr` in nested handlers). Host-side socket storage such as
# `it->second.addr` and `f.addr` is not guest memory and must not trip the class rule. Integral
# conversion casts and unary spelling tricks between the pointer cast and descriptor are part of
# the evasion class. Legitimate uses never match: truthiness and size checks carry no cast, and
# `guest_ptr<T>(x.addr)` has no `*)` ahead of the member.
IPC_ADDR_EXPR_RE = (
    r"(?:\b(?:b|in|out)\.addr\b"
    r"|\b[rq]\.[xabwc]\s*\[[^\]]+\]\s*\.addr\b)"
)
INTEGRAL_CAST_OR_UNARY_RE = (
    r"(?:\s*(?:"
    r"\(\s*(?:const\s+)?(?:u?int(?:8|16|32|64)_t|uintptr_t|size_t)\s*\)"
    r"|\(|\+|-|~"
    r")\s*)*"
)
RAW_ADDR_CAST_RE = (
    r"\(\s*(?:const\s+)?[A-Za-z_][\w:\s<>]*?\s*\*\s*\)"
    + INTEGRAL_CAST_OR_UNARY_RE
    + IPC_ADDR_EXPR_RE
)
CXX_ADDR_CAST_RE = (
    r"(?:reinterpret|static|const)_cast\s*<[^;]*?\*>\s*\("
    + INTEGRAL_CAST_OR_UNARY_RE
    + IPC_ADDR_EXPR_RE
)

# NVN ABI inputs and recorded address operands are guest addresses; host blobs aren't.
NVN_A_EXPR_RE = r"\bA\s*\("
NVN_EXEC_ARG_EXPR_RE = r"(?:\bo\s*\.\s*)?\ba\s*\["


def raw_pointer_casts(expr):
    c_cast = r"\(\s*(?:const\s+)?[A-Za-z_][\w:\s<>]*?\s*\*\s*\)"
    cxx_cast = r"(?:reinterpret|static|const)_cast\s*<[^;]*?\*>\s*\("
    return tuple(cast + INTEGRAL_CAST_OR_UNARY_RE + expr for cast in (c_cast, cxx_cast))


NVN_API_CASTS = raw_pointer_casts(NVN_A_EXPR_RE)
NVN_EXEC_CASTS = raw_pointer_casts(NVN_EXEC_ARG_EXPR_RE)

RULES = [
    # Loader: module bytes, MOD0/bss, relocations, and symbol strings all live in guest memory.
    rule(
        "loader structured reads use translated memory",
        LOADER,
        "T rd(uint64_t a)",
        "memcpy(&v, guest_ptr<const void>(a), sizeof v)",
        ("memcpy(&v, (const void*)a, sizeof v)", "memcpy(&v, (void*)a, sizeof v)"),
    ),
    rule(
        "loader relocation writes use translated memory",
        LOADER,
        "void wr64(uint64_t a, uint64_t v)",
        "memcpy(guest_ptr<void>(a), &v, 8)",
        "memcpy((void*)a, &v, 8)",
    ),
    rule(
        "loader relocation symbol names use translated memory",
        LOADER,
        "void relocate(size_t mi)",
        "const char* name = guest_ptr<const char>(B + d.strtab + s.name);",
        "const char* name = (const char*)(B + d.strtab + s.name);",
    ),
    rule(
        "loader module image read uses translated memory",
        LOADER,
        "void load_modules(const std::string& manifest)",
        "fread(guest_ptr<void>(m.base), 1, m.size, fp)",
        "fread((void*)m.base, 1, m.size, fp)",
    ),
    rule(
        "loader MOD0 check uses translated memory",
        LOADER,
        "void load_modules(const std::string& manifest)",
        "memcmp(guest_ptr<const void>(m.base + mod0),",
        "memcmp((void*)(m.base + mod0),",
    ),
    rule(
        "loader bss clear uses translated memory",
        LOADER,
        "void load_modules(const std::string& manifest)",
        "memset(guest_ptr<void>(m.base + m.bss_off), 0, m.bss_end - m.bss_off)",
        "memset((void*)(m.base + m.bss_off), 0, m.bss_end - m.bss_off)",
    ),
    rule(
        "loader export symbol names use translated memory",
        LOADER,
        "void load_modules(const std::string& manifest)",
        "const char* name = guest_ptr<const char>(m.base + d.strtab + s.name);",
        "const char* name = (const char*)(m.base + d.strtab + s.name);",
    ),

    # Kernel atomics and TLS/thread setup.
    rule(
        "kernel atomic_load32 uses translated memory",
        KERNEL,
        "uint32_t atomic_load32(uint64_t a)",
        "__atomic_load_n(guest_ptr<uint32_t>(a), __ATOMIC_SEQ_CST)",
        "__atomic_load_n((uint32_t*)a, __ATOMIC_SEQ_CST)",
    ),
    rule(
        "kernel atomic_load64 uses translated memory",
        KERNEL,
        "uint64_t atomic_load64(uint64_t a)",
        "__atomic_load_n(guest_ptr<uint64_t>(a), __ATOMIC_SEQ_CST)",
        "__atomic_load_n((uint64_t*)a, __ATOMIC_SEQ_CST)",
    ),
    rule(
        "kernel atomic_store32 uses translated memory",
        KERNEL,
        "void atomic_store32(uint64_t a, uint32_t v)",
        "__atomic_store_n(guest_ptr<uint32_t>(a), v, __ATOMIC_SEQ_CST)",
        "__atomic_store_n((uint32_t*)a, v, __ATOMIC_SEQ_CST)",
    ),
    rule(
        "kernel cas32 uses translated memory",
        KERNEL,
        "bool cas32(uint64_t a, uint32_t& expect, uint32_t v)",
        "__atomic_compare_exchange_n(guest_ptr<uint32_t>(a), &expect, v, false, __ATOMIC_SEQ_CST",
        "__atomic_compare_exchange_n((uint32_t*)a, &expect, v, false, __ATOMIC_SEQ_CST",
    ),
    rule(
        "kernel thread-local register block is cleared through translated memory",
        KERNEL,
        "std::shared_ptr<KThread> make_thread(uint64_t entry, uint64_t arg, uint64_t sp, int prio, int core)",
        "memset(guest_ptr<void>(t->tlr), 0, 0x200)",
        "memset((void*)t->tlr, 0, 0x200)",
    ),

    # Kernel diagnostics and SVC data copies.
    rule(
        "kernel timed svc frame chain uses translated memory",
        KERNEL,
        "void svc_dispatch(CPUState* ctx, uint32_t imm, uint64_t pc) {",
        (
            "*guest_ptr<const uint64_t>(fp + 8)",
            "*guest_ptr<const uint64_t>(fp)",
        ),
        ("*(uint64_t*)(fp + 8)", "*(uint64_t*)fp"),
    ),
    rule(
        "kernel svc MapMemory copies through translated memory",
        KERNEL,
        "static void svc_dispatch_impl(CPUState* ctx, uint32_t imm, uint64_t pc) {",
        "memcpy(guest_ptr<void>(dst), guest_ptr<const void>(src), size)",
        "memcpy((void*)dst, (void*)src, size)",
    ),
    rule(
        "kernel svc UnmapMemory copies through translated memory",
        KERNEL,
        "static void svc_dispatch_impl(CPUState* ctx, uint32_t imm, uint64_t pc) {",
        "memcpy(guest_ptr<void>(src), guest_ptr<const void>(dst), size)",
        "memcpy((void*)src, (void*)dst, size)",
    ),
    rule(
        "kernel svc QueryMemory writes through translated memory",
        KERNEL,
        "static void svc_dispatch_impl(CPUState* ctx, uint32_t imm, uint64_t pc) {",
        "memcpy(guest_ptr<void>(X(0)), &mi, sizeof mi)",
        "memcpy((void*)X(0), &mi, sizeof mi)",
    ),
    rule(
        "kernel svc MapSharedMemory writes through translated memory",
        KERNEL,
        "static void svc_dispatch_impl(CPUState* ctx, uint32_t imm, uint64_t pc) {",
        "memcpy(guest_ptr<void>(addr), sm->backing.data(), std::min<uint64_t>(size, sm->backing.size()))",
        "memcpy((void*)addr, sm->backing.data(), std::min<uint64_t>(size, sm->backing.size()))",
    ),
    rule(
        "kernel svc UnmapSharedMemory reads through translated memory",
        KERNEL,
        "static void svc_dispatch_impl(CPUState* ctx, uint32_t imm, uint64_t pc) {",
        "memcpy(sm->backing.data(), guest_ptr<const void>(addr), std::min<uint64_t>(size, sm->backing.size()))",
        "memcpy(sm->backing.data(), (void*)addr, std::min<uint64_t>(size, sm->backing.size()))",
    ),
    rule(
        "kernel WaitSynchronization handles are read through translated memory",
        KERNEL,
        "static void svc_dispatch_impl(CPUState* ctx, uint32_t imm, uint64_t pc) {",
        "memcpy(&h, guest_ptr<const void>(hp + 4 * i), 4)",
        "memcpy(&h, (void*)(hp + 4 * i), 4)",
    ),
    rule(
        "kernel ConnectToNamedPort reads the guest string through translated memory",
        KERNEL,
        "static void svc_dispatch_impl(CPUState* ctx, uint32_t imm, uint64_t pc) {",
        "memcpy(name, guest_ptr<const void>(X(1)), 12)",
        "memcpy(name, (void*)X(1), 12)",
    ),
    rule(
        "kernel OutputDebugString reads through translated memory",
        KERNEL,
        "static void svc_dispatch_impl(CPUState* ctx, uint32_t imm, uint64_t pc) {",
        "std::string s(guest_ptr<const char>(X(0)), (size_t)X(1));",
        "std::string s((const char*)X(0), (size_t)X(1));",
    ),
    rule(
        "kernel shared-memory mapping returns translated memory",
        KERNEL,
        "uint8_t* kernel_shmem_ptr(KObject* o)",
        "return sm->mapped ? guest_ptr<uint8_t>(sm->mapped) : sm->backing.data();",
        "return sm->mapped ? (uint8_t*)sm->mapped : sm->backing.data();",
    ),
    rule(
        "kernel dump frame chain uses translated memory",
        KERNEL,
        "void kernel_dump_threads()",
        (
            "*guest_ptr<const uint64_t>(fp + 8)",
            "*guest_ptr<const uint64_t>(fp)",
        ),
        ("*(uint64_t*)(fp + 8)", "*(uint64_t*)fp"),
    ),
    rule(
        "kernel dump waits use translated memory",
        KERNEL,
        "void kernel_dump_threads()",
        (
            "guest_ptr<const uint32_t>(t->where_key - 0x18)",
            "memcpy(&h, guest_ptr<const void>(t->last_args[1] + 4 * i), 4)",
        ),
        (
            "(const uint32_t*)(t->where_key - 0x18)",
            "memcpy(&h, (void*)(t->last_args[1] + 4 * i), 4)",
        ),
    ),
    rule(
        "kernel RECOMP_PEEK memory dump uses translated memory",
        KERNEL,
        "void kernel_dump_threads()",
        "guest_ptr<const uint32_t>(a + o)",
        "(const uint32_t*)(a + o)",
    ),

    # IPC HIPC/CMIF/TIPC decode and reply writes.
    rule(
        "IPC rd32 uses translated memory",
        IPC,
        "uint32_t rd32(uint64_t a)",
        "memcpy(&v, guest_ptr<void>(a), 4)",
        "memcpy(&v, (void*)a, 4)",
    ),
    rule(
        "IPC process-id copy uses translated memory",
        IPC,
        "void parse(uint64_t buf, Parsed& p, Request& r)",
        "memcpy(&r.pid, guest_ptr<void>(q), 8)",
        "memcpy(&r.pid, (void*)q, 8)",
    ),
    rule(
        "IPC response header write uses translated memory",
        IPC,
        "void write_reply(uint64_t buf, uint64_t bufsize, const Request& r, bool tipc, bool domain,",
        "memcpy(guest_ptr<void>(buf), w.data(), w.size() * 4)",
        "memcpy((void*)buf, w.data(), w.size() * 4)",
    ),
    rule(
        "IPC response payload write uses translated memory",
        IPC,
        "void write_reply(uint64_t buf, uint64_t bufsize, const Request& r, bool tipc, bool domain,",
        "memcpy(guest_ptr<void>(buf + w.size() * 4), raw.data(), raw.size())",
        "memcpy((void*)(buf + w.size() * 4), raw.data(), raw.size())",
    ),
    rule(
        "IPC TIPC input pointer uses translated memory",
        IPC,
        "uint32_t ipc_send_sync_request(CPUState* ctx, uint32_t handle, uint64_t buf, uint64_t size)",
        "r.in = guest_ptr<const uint8_t>(p.data);",
        "r.in = (const uint8_t*)p.data;",
    ),
    rule(
        "IPC CMIF domain header uses translated memory",
        IPC,
        "uint32_t ipc_send_sync_request(CPUState* ctx, uint32_t handle, uint64_t buf, uint64_t size)",
        "memcpy(b, guest_ptr<void>(raw), 16)",
        "memcpy(b, (void*)raw, 16)",
    ),
    rule(
        "IPC CMIF input pointer uses translated memory",
        IPC,
        "uint32_t ipc_send_sync_request(CPUState* ctx, uint32_t handle, uint64_t buf, uint64_t size)",
        "r.in = guest_ptr<const uint8_t>(hdr + 16);",
        "r.in = (const uint8_t*)(hdr + 16);",
    ),

    # nn::os coroutine frame memory and jump slots.
    rule(
        "nn::os coroutine frame writes use translated memory",
        HLE_OS,
        "void write_frame(CPUState* c, uint64_t h)",
        "uint64_t* q = guest_ptr<uint64_t>(h);",
        "uint64_t* q = (uint64_t*)h;",
    ),
    rule(
        "nn::os coroutine frame reads use translated memory",
        HLE_OS,
        "void read_frame(CPUState* c, uint64_t h)",
        "const uint64_t* q = guest_ptr<const uint64_t>(h);",
        "const uint64_t* q = (const uint64_t*)h;",
    ),
    rule(
        "nn::os coroutine target slot is read through translated memory",
        HLE_OS,
        "void eng_jump(CPUState* ctx)",
        "uint64_t th = *guest_ptr<uint64_t>(target_slot);",
        "uint64_t th = *(uint64_t*)target_slot;",
    ),
    rule(
        "nn::os coroutine save slot is written through translated memory",
        HLE_OS,
        "void eng_jump(CPUState* ctx)",
        "*guest_ptr<uint64_t>(save_slot) = h;",
        "*(uint64_t*)save_slot = h;",
    ),

    # Host crash diagnostics and rtld private data.
    rule(
        "host crash stack dump uses translated memory",
        HOST_MAIN,
        "void print_guest_state()",
        "uint64_t* q = guest_ptr<uint64_t>(a + i);",
        "uint64_t* q = (uint64_t*)(a + i);",
    ),
    rule(
        "host crash stack guard read uses translated memory",
        HOST_MAIN,
        "void print_guest_state()",
        "*guest_ptr<uint64_t>(g)",
        "*(uint64_t*)g",
    ),
    rule(
        "host rtld lookup slot is written through translated memory",
        HOST_MAIN,
        "int main(int argc, char** argv) {",
        "memcpy(guest_ptr<void>(p), &slot, 8);",
        "memcpy((void*)p, &slot, 8);",
    ),

    # Services: ipc.cpp keeps every Buf.addr canonical, so each dereference inside a service
    # handler must pass through guest_ptr. The class rules (forbidden_regex) reject C and C++
    # pointer casts of recognized IPC descriptor expressions, including integral-cast and unary
    # evasions; the pinned rules keep each individual copy site honest.
    rule(
        "bsd Poll copies the pollfd array through translated memory",
        SVC_BSD,
        "void handle(Request& r) {",
        (
            "memcpy(p.data(), guest_ptr<const void>(in.addr), std::min<uint64_t>(in.size, p.size() * 8))",
            "memcpy(guest_ptr<void>(out.addr), p.data(), std::min<uint64_t>(out.size, p.size() * 8))",
        ),
        (
            "memcpy(p.data(), (void*)in.addr, std::min<uint64_t>(in.size, p.size() * 8))",
            "memcpy((void*)out.addr, p.data(), std::min<uint64_t>(out.size, p.size() * 8))",
        ),
    ),
    rule(
        "bsd eventfd read and write copy through translated memory",
        SVC_BSD,
        "void handle(Request& r) {",
        (
            "memcpy(guest_ptr<void>(b.addr), &v, 8)",
            "memcpy(&v, guest_ptr<const void>(b.addr), 8)",
        ),
        (
            "memcpy((void*)b.addr, &v, 8)",
            "memcpy(&v, (void*)b.addr, 8)",
        ),
    ),
    rule(
        "bsd socket recv and send paths use translated memory",
        SVC_BSD,
        "void handle(Request& r) {",
        (
            "guest_ptr<uint8_t>(b.addr)[i] = f.rx[i]",
            "const uint8_t* d = guest_ptr<const uint8_t>(b.addr);",
        ),
        (
            "((uint8_t*)b.addr)[i] = f.rx[i]",
            "const uint8_t* d = (const uint8_t*)b.addr;",
        ),
    ),
    rule(
        "bsd accept, bind and connect sockaddr copies use translated memory",
        SVC_BSD,
        "void handle(Request& r) {",
        (
            "memcpy(guest_ptr<void>(b.addr), a, 16)",
            "memcpy(it->second.addr, guest_ptr<const void>(b.addr), std::min<uint64_t>(b.size, 16))",
            "memcpy(a, guest_ptr<const void>(b.addr), std::min<uint64_t>(b.size, 16))",
        ),
        (
            "memcpy((void*)b.addr, a, 16)",
            "memcpy(it->second.addr, (void*)b.addr, std::min<uint64_t>(b.size, 16))",
            "memcpy(a, (void*)b.addr, std::min<uint64_t>(b.size, 16))",
        ),
    ),
    rule(
        "bsd sockname and sockopt writes use translated memory",
        SVC_BSD,
        "void handle(Request& r) {",
        (
            "memset(guest_ptr<void>(b.addr), 0, b.size)",
            "memcpy(guest_ptr<void>(b.addr), it->second.addr, 16)",
            "memcpy(guest_ptr<void>(b.addr), &e, 4)",
        ),
        (
            "memset((void*)b.addr, 0, b.size)",
            "memcpy((void*)b.addr, it->second.addr, 16)",
            "memcpy((void*)b.addr, &e, 4)",
        ),
    ),
    rule(
        "bsd never casts an IPC buffer address raw",
        SVC_BSD,
        None,
        (),
        (),
        (RAW_ADDR_CAST_RE, CXX_ADDR_CAST_RE),
    ),
    rule(
        "fs romfs storage reads into translated memory",
        SVC_FS,
        "std::shared_ptr<Service> make_romfs_storage() {",
        "romfs().read(off, guest_ptr<uint8_t>(b.addr), std::min(size, b.size))",
        "romfs().read(off, (uint8_t*)b.addr, std::min(size, b.size))",
    ),
    rule(
        "fs guest path strings are read through translated memory",
        SVC_FS,
        "std::string guest_path(const Request& r) {",
        (
            "memcpy(buf, guest_ptr<const void>(r.x[0].addr), std::min<uint64_t>(r.x[0].size, 0x301))",
            "memcpy(buf, guest_ptr<const void>(r.a[0].addr), std::min<uint64_t>(r.a[0].size, 0x301))",
        ),
        (
            "memcpy(buf, (void*)r.x[0].addr, std::min<uint64_t>(r.x[0].size, 0x301))",
            "memcpy(buf, (void*)r.a[0].addr, std::min<uint64_t>(r.a[0].size, 0x301))",
        ),
    ),
    rule(
        "fs file reads and writes use translated memory",
        SVC_FS,
        "std::shared_ptr<Service> make_file(fs::path p, uint32_t mode) {",
        (
            "f->read(guest_ptr<char>(b.addr), (std::streamsize)std::min(size, b.size))",
            "f->write(guest_ptr<const char>(b.addr), (std::streamsize)std::min(size, b.size))",
        ),
        (
            "f->read((char*)b.addr, (std::streamsize)std::min(size, b.size))",
            "f->write((const char*)b.addr, (std::streamsize)std::min(size, b.size))",
        ),
    ),
    rule(
        "fs directory reads copy through translated memory",
        SVC_FS,
        "std::shared_ptr<Service> make_dir(fs::path p, uint32_t filter) {",
        "memcpy(guest_ptr<void>(b.addr), entries->data() + *pos, n * sizeof(DirEntry))",
        "memcpy((void*)b.addr, entries->data() + *pos, n * sizeof(DirEntry))",
    ),
    rule(
        "fs never casts an IPC buffer address raw",
        SVC_FS,
        None,
        (),
        (),
        (RAW_ADDR_CAST_RE, CXX_ADDR_CAST_RE),
    ),
    rule(
        "am storage accessor copies use translated memory",
        SVC_AM,
        "struct Storage : Service {",
        (
            "memcpy(d->data() + off, guest_ptr<const void>(b.addr), b.size)",
            "memcpy(guest_ptr<void>(b.addr), d->data() + off,",
        ),
        (
            "memcpy(d->data() + off, (void*)b.addr, b.size)",
            "memcpy((void*)b.addr, d->data() + off,",
        ),
    ),
    rule(
        "am lm logger reads the log packet through translated memory",
        SVC_AM,
        "std::shared_ptr<Service> make_lm() {",
        "lm_log(guest_ptr<const uint8_t>(b.addr), (size_t)b.size)",
        "lm_log((const uint8_t*)b.addr, (size_t)b.size)",
    ),
    rule(
        "am never casts an IPC buffer address raw",
        SVC_AM,
        None,
        (),
        (),
        (RAW_ADDR_CAST_RE, CXX_ADDR_CAST_RE),
    ),
    rule(
        "account profile user-data buffer is cleared through translated memory",
        SVC_ACCOUNT,
        "std::shared_ptr<Service> make_profile() {",
        "memset(guest_ptr<void>(b.addr), 0, b.size)",
        "memset((void*)b.addr, 0, b.size)",
    ),
    rule(
        "account user-id list writes use translated memory",
        SVC_ACCOUNT,
        "std::shared_ptr<Service> make_acc(const char* n) {",
        (
            "memset(guest_ptr<void>(b.addr), 0, b.size)",
            "memcpy(guest_ptr<void>(b.addr), k_user_uid, 16)",
        ),
        (
            "memset((void*)b.addr, 0, b.size)",
            "memcpy((void*)b.addr, k_user_uid, 16)",
        ),
    ),
    rule(
        "account never casts an IPC buffer address raw",
        SVC_ACCOUNT,
        None,
        (),
        (),
        (RAW_ADDR_CAST_RE, CXX_ADDR_CAST_RE),
    ),
    rule(
        "misc nfp indexed device-handle output uses translated memory",
        SVC_MISC,
        "std::shared_ptr<Service> make_nfp_user() {",
        "memcpy(guest_ptr<void>(r.c[0].addr), &joueur1, 8)",
        "memcpy((void*)r.c[0].addr, &joueur1, 8)",
    ),
    rule(
        "misc csrng random bytes use translated memory",
        SVC_MISC,
        "struct Registrar {",
        "guest_ptr<uint8_t>(b.addr)[i] = (uint8_t)rng()",
        "((uint8_t*)b.addr)[i] = (uint8_t)rng()",
    ),
    rule(
        "misc never casts an IPC buffer address raw",
        SVC_MISC,
        None,
        (),
        (),
        (RAW_ADDR_CAST_RE, CXX_ADDR_CAST_RE),
    ),
    rule(
        "time ToPosixTime output uses translated memory",
        SVC_TIME,
        "std::shared_ptr<Service> make_timezone() {",
        "memcpy(guest_ptr<void>(b.addr), &t, 8)",
        "memcpy((void*)b.addr, &t, 8)",
    ),
    rule(
        "time never casts an IPC buffer address raw",
        SVC_TIME,
        None,
        (),
        (),
        (RAW_ADDR_CAST_RE, CXX_ADDR_CAST_RE),
    ),
    rule(
        "hid never casts an IPC buffer address raw",
        SVC_HID,
        None,
        (),
        (),
        (RAW_ADDR_CAST_RE, CXX_ADDR_CAST_RE),
    ),
    # A raw output pointer in vi_list_displays crashed before the renderer gate.
    rule("graphics HLE never casts an API argument raw", HLE_GFX, None, (),
         forbidden_regex=NVN_API_CASTS),
    rule("command recording never casts an API argument raw", NVN_CMD, None, (),
         forbidden_regex=NVN_API_CASTS),
    rule("command execution never casts an operand raw", NVN_EXEC, None, (),
         forbidden_regex=NVN_EXEC_CASTS),
    rule("NVN state uses translated guest memory", NVN_CMD, "T& at(uint64_t a, size_t off)",
         "return *P<T>(a + off);", "return *(T*)(a + off);"),
    rule("NVN command snapshots don't cast guest addresses raw", NVN_CMD, None, (),
         forbidden_regex=raw_pointer_casts(r"\b(?:addr|ctx->sp|p)\b")),
    rule("NVN execution dumps don't cast guest buffers raw", NVN_EXEC, None, (),
         forbidden_regex=raw_pointer_casts(r"\bs\.(?:vb|ubo)\s*\[")),
    # a_device_name (and the other audio ABI handlers) receive guest addresses in registers.
    rule("audio HLE never casts a guest register raw", HLE_AUDIO, None, (),
         forbidden_regex=raw_pointer_casts(r"\bctx\s*->\s*x\s*\[")),
    rule("audio HLE never casts the guest stream format raw", HLE_AUDIO,
         "void open_stream(CPUState* ctx, uint64_t s, uint64_t ev, uint64_t fmt)", (),
         forbidden_regex=raw_pointer_casts(r"\bfmt\b")),
]


@unittest.skipUnless(sys.platform == "darwin", "Darwin guest-memory layout guard")
class DarwinGuestMemoryGuardTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sources = {}
        for relpath in {r.relpath for r in RULES}:
            path = RUNTIME / relpath
            cls.sources[relpath] = strip_cpp_comments_and_strings(path.read_text(encoding="utf-8"))

    def test_comment_and_string_literals_do_not_satisfy_or_trigger_the_scan(self):
        sample = r'''
        // memcpy((void*)dst, (void*)src, size);
        /* const char* name = (const char*)(B + d.strtab + s.name); */
        const char* prose = "memcpy((void*)buf, w.data(), w.size() * 4)";
        '''
        stripped = compact(strip_cpp_comments_and_strings(sample))
        self.assertNotIn(compact("memcpy((void*)dst, (void*)src, size)"), stripped)
        self.assertNotIn(compact("const char* name = (const char*)(B + d.strtab + s.name);"), stripped)
        self.assertNotIn(compact("memcpy((void*)buf, w.data(), w.size() * 4)"), stripped)

    def test_ipc_addr_cast_class_regexes_cover_evasions_without_host_false_positives(self):
        raw_evasions = (
            "(void*)b.addr",
            "(const uint8_t*)in.addr",
            "(unsigned char*)out.addr",
            "(void*)(uintptr_t)b.addr",
            "(void*)+b.addr",
            "memcpy((void*)r.c[0].addr, &v, 8)",
            "memcpy((void*)r.x[0].addr, &v, 8)",
        )
        cxx_evasions = (
            "static_cast<void*>(b.addr)",
            "reinterpret_cast<uint8_t*>(r.c[0].addr)",
        )
        for sample in raw_evasions:
            self.assertIsNotNone(re.search(RAW_ADDR_CAST_RE, sample), sample)
        for sample in cxx_evasions:
            self.assertIsNotNone(re.search(CXX_ADDR_CAST_RE, sample), sample)

        legitimate = (
            "if (b.addr && b.size >= 8)",
            "if (!r.c.empty() && r.c[0].addr && r.c[0].size >= 8)",
            "memset(guest_ptr<void>(b.addr), 0, b.size)",
            "guest_ptr<uint8_t>(b.addr)[i] = v",
            "(void*)it->second.addr",
            "(void*)f.addr",
            "memcpy(it->second.addr, guest_ptr<const void>(b.addr), 16)",
        )
        for sample in legitimate:
            self.assertIsNone(re.search(RAW_ADDR_CAST_RE, sample), sample)
            self.assertIsNone(re.search(CXX_ADDR_CAST_RE, sample), sample)

    def test_nvn_cast_class_regexes_cover_evasions_without_host_blob_false_positives(self):
        for patterns, raw, translated in (
            (NVN_API_CASTS, ("(void*)A(0)", "reinterpret_cast<uint8_t*>((uintptr_t)A(1))"),
             ("P<uint8_t>(A(0))", "(uint64_t)A(0)")),
            (NVN_EXEC_CASTS, ("*(uint32_t*)(a[0] + k)", "reinterpret_cast<uint32_t*>(o.a[3])"),
             ("P<uint32_t>(a[0] + k)", "(const uint64_t*)o.blob.data()", "(uint32_t)a[1]")),
        ):
            for sample in raw:
                self.assertTrue(any(re.search(p, sample) for p in patterns), sample)
            for sample in translated:
                self.assertFalse(any(re.search(p, sample) for p in patterns), sample)

    def test_native_runtime_guest_memory_boundaries_use_guest_ptr(self):
        failures = []
        for item in RULES:
            source = self.sources[item.relpath]
            scope = braced_scope(source, item.marker, item.label) if item.marker else source
            got = compact(scope)
            for expected in item.positive:
                if compact(expected) not in got:
                    failures.append(
                        f"{item.label}: missing positive boundary mechanism `{expected}` in "
                        f"recomp/runtime/{item.relpath}. {WHY}"
                    )
            for bad in item.forbidden:
                if compact(bad) in got:
                    failures.append(
                        f"{item.label}: forbidden raw canonical dereference `{bad}` returned in "
                        f"recomp/runtime/{item.relpath}. {WHY}"
                    )
            for pattern in item.forbidden_regex:
                hit = re.search(pattern, scope)
                if hit:
                    failures.append(
                        f"{item.label}: raw canonical guest pointer cast `{hit.group(0)}` in "
                        f"recomp/runtime/{item.relpath}. {WHY}"
                    )
        if failures:
            self.fail("\n\n".join(failures))


if __name__ == "__main__":
    unittest.main()
