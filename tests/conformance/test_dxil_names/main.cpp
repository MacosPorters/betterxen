// SPDX-License-Identifier: GPL-3.0-or-later
//
// bx_dxil_find_name (shims/d3d12_xs/dxil_names.cpp): the global names of a DXIL module.
//
// Two independent sources of expected results:
//   1. DXC 1.9.2609 outputs kept in the tree. Their HLSL is beside them, and DXIL names the
//      operations a shader uses "dx.op.<operation>.<type>" (DXIL.rst): a shader that takes
//      SV_DispatchThreadID declares dx.op.threadId.i32, one that calls InterlockedAdd on a 64-bit
//      image declares dx.op.atomicBinOp.i64. Neither calls a console-only operation.
//   2. Bitcode written here from the LLVM bitstream format ("LLVM Bitcode File Format": magic,
//      ENTER_SUBBLOCK, END_BLOCK, DEFINE_ABBREV, UNABBREV_RECORD, BLOCKINFO, MODULE_BLOCK 8,
//      VALUE_SYMTAB_BLOCK 14, VST_ENTRY). The writer below shares no code with the reader.
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "dxil_names.h"

#include "atomic64_image.h"   // g_atomic64_image_cs
#include "fill_cs66.h"        // g_fill_cs66

namespace {

int g_checks = 0, g_failed = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: test_dxil_names: %s\n", what);
    }
}

uint32_t u32(const unsigned char* at) {
    uint32_t v;
    std::memcpy(&v, at, 4);
    return v;
}

// The LLVM bitcode of a DXBC container's DXIL part: chunk table at 32, each chunk a fourcc and a
// size; the part is an 8-byte program header, then magic, version, bitcode offset, bitcode size.
bool dxil_bitcode(const unsigned char* bytes, size_t len, const uint8_t** bitcode, size_t* size) {
    if (len < 32 || std::memcmp(bytes, "DXBC", 4) != 0) return false;
    const uint32_t count = u32(bytes + 28);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t at = u32(bytes + 32 + 4 * i);
        if (at + 8 > len || std::memcmp(bytes + at, "DXIL", 4) != 0) continue;
        const unsigned char* part = bytes + at + 8;
        const uint32_t part_size = u32(bytes + at + 4);
        if (part_size < 24 || std::memcmp(part + 8, "DXIL", 4) != 0) return false;
        *bitcode = part + 8 + u32(part + 16);
        *size = u32(part + 20);
        return true;
    }
    return false;
}

// --- a bitstream writer, from the format ---
struct Writer {
    std::vector<uint8_t> bytes;
    uint64_t bits = 0;
    void put(uint64_t value, unsigned n) {
        for (unsigned i = 0; i < n; ++i, ++bits) {
            if ((bits & 7) == 0) bytes.push_back(0);
            if ((value >> i) & 1) bytes.back() |= static_cast<uint8_t>(1u << (bits & 7));
        }
    }
    void vbr(uint64_t value, unsigned n) {
        const uint64_t more = 1ull << (n - 1);
        while (value >= more) {
            put((value & (more - 1)) | more, n);
            value >>= n - 1;
        }
        put(value, n);
    }
    void align32() {
        while (bits & 31) put(0, 1);
    }
    // ENTER_SUBBLOCK: returns where its length word is, to be filled by end_block.
    size_t enter(unsigned width, unsigned block, unsigned new_width) {
        put(1, width);
        vbr(block, 8);
        vbr(new_width, 4);
        align32();
        const size_t at = bytes.size();
        put(0, 32);
        return at;
    }
    void end_block(unsigned width, size_t length_at) {
        put(0, width);
        align32();
        const uint32_t words = static_cast<uint32_t>((bytes.size() - length_at - 4) / 4);
        std::memcpy(&bytes[length_at], &words, 4);
    }
    void unabbreviated(unsigned width, unsigned code, const std::vector<uint64_t>& ops) {
        put(3, width);
        vbr(code, 6);
        vbr(ops.size(), 6);
        for (uint64_t op : ops) vbr(op, 6);
    }
};

unsigned char6(char c) {
    if (c >= 'a' && c <= 'z') return static_cast<unsigned>(c - 'a');
    if (c >= 'A' && c <= 'Z') return static_cast<unsigned>(c - 'A') + 26;
    if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0') + 52;
    return c == '.' ? 62 : 63;
}

enum class How { Char6, EightBit, Unabbreviated, Local7Bit };
struct Name {
    const char* text;
    How how;
};

// A module whose symbol table holds `names`. BLOCKINFO gives the symbol table two abbreviations
// (ids 4 and 5); one more is defined inside the table itself (id 6).
std::vector<uint8_t> module_with(const std::vector<Name>& names, bool with_symtab = true) {
    Writer w;
    w.put('B', 8);
    w.put('C', 8);
    w.put(0xC0, 8);
    w.put(0xDE, 8);
    const size_t module = w.enter(2, 8, 3);
    {
        const size_t info = w.enter(3, 0, 2);
        w.unabbreviated(2, 1 /* SETBID */, {14});
        // id 4: [Fixed(3) code, VBR(8) value id, Array, Fixed(8)]
        w.put(2, 2);
        w.vbr(4, 5);
        w.put(0, 1); w.put(1, 3); w.vbr(3, 5);
        w.put(0, 1); w.put(2, 3); w.vbr(8, 5);
        w.put(0, 1); w.put(3, 3);
        w.put(0, 1); w.put(1, 3); w.vbr(8, 5);
        // id 5: [literal 1 (VST_ENTRY), VBR(8) value id, Array, Char6]
        w.put(2, 2);
        w.vbr(4, 5);
        w.put(1, 1); w.vbr(1, 8);
        w.put(0, 1); w.put(2, 3); w.vbr(8, 5);
        w.put(0, 1); w.put(3, 3);
        w.put(0, 1); w.put(4, 3);
        w.end_block(2, info);
    }
    {   // a block the reader has no use for (a type table), with a record in it
        const size_t other = w.enter(3, 17, 4);
        w.unabbreviated(4, 1, {7});
        w.unabbreviated(4, 7, {32});
        w.end_block(4, other);
    }
    w.unabbreviated(3, 1 /* MODULE_CODE_VERSION */, {1});
    if (with_symtab) {
        const size_t table = w.enter(3, 14, 4);
        // id 6, local: [literal 1, VBR(8) value id, Array, Fixed(7)]
        w.put(2, 4);
        w.vbr(4, 5);
        w.put(1, 1); w.vbr(1, 8);
        w.put(0, 1); w.put(2, 3); w.vbr(8, 5);
        w.put(0, 1); w.put(3, 3);
        w.put(0, 1); w.put(1, 3); w.vbr(7, 5);
        uint64_t id = 0;
        for (const Name& name : names) {
            const size_t n = std::strlen(name.text);
            if (name.how == How::Unabbreviated) {
                std::vector<uint64_t> ops{id};
                for (size_t i = 0; i < n; ++i) ops.push_back(static_cast<unsigned char>(name.text[i]));
                w.unabbreviated(4, 1, ops);
            } else if (name.how == How::EightBit) {
                w.put(4, 4);
                w.put(1, 3);
                w.vbr(id, 8);
                w.vbr(n, 6);
                for (size_t i = 0; i < n; ++i) w.put(static_cast<unsigned char>(name.text[i]), 8);
            } else if (name.how == How::Char6) {
                w.put(5, 4);
                w.vbr(id, 8);
                w.vbr(n, 6);
                for (size_t i = 0; i < n; ++i) w.put(char6(name.text[i]), 6);
            } else {
                w.put(6, 4);
                w.vbr(id, 8);
                w.vbr(n, 6);
                for (size_t i = 0; i < n; ++i) w.put(static_cast<unsigned char>(name.text[i]), 7);
            }
            ++id;
        }
        w.end_block(4, table);
    }
    w.end_block(3, module);
    return w.bytes;
}

BxDxilNames find(const std::vector<uint8_t>& bitcode, const char* prefix, std::string* name = nullptr) {
    char first[64] = "untouched";
    const BxDxilNames result = bx_dxil_find_name(bitcode.data(), bitcode.size(), prefix, first, sizeof(first));
    if (name) *name = first;
    return result;
}

} // namespace

int main() {
    // --- 1. real DXIL ---
    struct Real {
        const char* what;
        const unsigned char* bytes;
        size_t len;
        const char* declared;   // an operation the shader's source makes certain
    };
    const Real reals[] = {
        {"fill_cs66 (SV_DispatchThreadID)", g_fill_cs66, sizeof(g_fill_cs66), "dx.op.threadId"},
        {"atomic64_image (InterlockedAdd on a 64-bit image)", g_atomic64_image_cs, sizeof(g_atomic64_image_cs), "dx.op.atomicBinOp"},
    };
    for (const Real& real : reals) {
        const uint8_t* bitcode = nullptr;
        size_t size = 0;
        const bool have = dxil_bitcode(real.bytes, real.len, &bitcode, &size);
        check(have, "the DXC output has a DXIL part with bitcode");
        if (!have) continue;
        char name[64] = {};
        char line[200];
        const BxDxilNames declared = bx_dxil_find_name(bitcode, size, real.declared, name, sizeof(name));
        std::snprintf(line, sizeof(line), "%s declares %s... (result %d, name '%s')", real.what, real.declared, static_cast<int>(declared), name);
        check(declared == BxDxilNames::Found && std::strncmp(name, real.declared, std::strlen(real.declared)) == 0, line);
        std::printf("%s: %s\n", real.what, name);
        const BxDxilNames xbox = bx_dxil_find_name(bitcode, size, "xbox.", name, sizeof(name));
        std::snprintf(line, sizeof(line), "%s calls no console-only operation (result %d)", real.what, static_cast<int>(xbox));
        check(xbox == BxDxilNames::None && name[0] == '\0', line);
        // The same bytes cut short are unreadable, never a wrong answer.
        const BxDxilNames cut = bx_dxil_find_name(bitcode, size / 3, "xbox.", name, sizeof(name));
        std::snprintf(line, sizeof(line), "%s cut to a third is unreadable (result %d)", real.what, static_cast<int>(cut));
        check(cut == BxDxilNames::Unreadable, line);
    }

    // --- 2. bitcode written here ---
    const std::vector<Name> ordinary = {{"dx.op.loadInput.f32", How::Char6}, {"main", How::EightBit}, {"dx.op.storeOutput.f32", How::Unabbreviated},
                                        {"llvm.used", How::Local7Bit}};
    check(find(module_with(ordinary), "xbox.") == BxDxilNames::None, "a module with only ordinary names: none found");
    std::string name;
    check(find(module_with(ordinary), "main", &name) == BxDxilNames::Found && name == "main", "the 8-bit name is read");
    check(find(module_with(ordinary), "dx.op.storeOutput", &name) == BxDxilNames::Found && name == "dx.op.storeOutput.f32",
          "the unabbreviated name is read");
    check(find(module_with(ordinary), "llvm.", &name) == BxDxilNames::Found && name == "llvm.used", "the name under a locally defined abbreviation is read");
    for (How how : {How::Char6, How::EightBit, How::Unabbreviated, How::Local7Bit}) {
        std::vector<Name> names = ordinary;
        names.insert(names.begin() + 2, Name{"xbox.TypedLoad.i32", how});
        check(find(module_with(names), "xbox.", &name) == BxDxilNames::Found && name == "xbox.TypedLoad.i32",
              "a console-only operation is found, however its name is encoded");
    }
    {   // a name that only contains the prefix later on is not a match
        std::vector<Name> names = ordinary;
        names.push_back({"not.xbox.TypedLoad", How::Char6});
        check(find(module_with(names), "xbox.") == BxDxilNames::None, "a name that merely contains the prefix is not a match");
    }
    check(find(module_with(ordinary, false), "xbox.") == BxDxilNames::Unreadable, "a module without a symbol table is unreadable, not 'none'");
    {
        std::vector<uint8_t> cut = module_with(ordinary);
        cut.resize(cut.size() - 8);
        check(find(cut, "xbox.") == BxDxilNames::Unreadable, "a module cut short is unreadable");
        std::vector<uint8_t> bad = module_with(ordinary);
        bad[1] = 'X';
        check(find(bad, "xbox.") == BxDxilNames::Unreadable, "bytes without the bitcode magic are unreadable");
    }
    {   // arbitrary bytes after the magic: any answer but a crash or a hang
        uint32_t state = 0x1234567u;
        bool survived = true;
        for (int round = 0; round < 2000; ++round) {
            std::vector<uint8_t> noise(4 + (state >> 20) % 512);
            for (uint8_t& b : noise) {
                state = state * 1664525u + 1013904223u;
                b = static_cast<uint8_t>(state >> 24);
            }
            noise[0] = 'B'; noise[1] = 'C'; noise[2] = 0xC0; noise[3] = 0xDE;
            char first[64];
            const BxDxilNames r = bx_dxil_find_name(noise.data(), noise.size(), "xbox.", first, sizeof(first));
            survived = survived && (r == BxDxilNames::Unreadable || r == BxDxilNames::None || r == BxDxilNames::Found);
        }
        check(survived, "2,000 buffers of arbitrary bytes are read without a fault");
    }

    if (g_failed) {
        std::printf("FAIL: test_dxil_names (%d of %d checks passed)\n", g_checks - g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_dxil_names (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
