#include "dxil_names.h"

#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr unsigned kBlockInfo = 0, kModule = 8, kValueSymtab = 14;
constexpr unsigned kTop = ~0u;
constexpr uint64_t kSetBid = 1, kVstEntry = 1;

struct Bits {
    const uint8_t* data;
    uint64_t size;   // bits
    uint64_t pos = 0;
    bool ok = true;

    uint64_t fixed(unsigned n) {
        if (n == 0) return 0;
        if (n > 64 || pos > size || size - pos < n) {
            ok = false;
            return 0;
        }
        uint64_t value = 0;
        for (unsigned got = 0; got < n;) {
            const unsigned shift = static_cast<unsigned>(pos & 7);
            const unsigned take = (8 - shift) < (n - got) ? (8 - shift) : (n - got);
            const uint64_t piece = (data[pos >> 3] >> shift) & ((1u << take) - 1);
            value |= piece << got;
            got += take;
            pos += take;
        }
        return value;
    }
    uint64_t vbr(unsigned n) {
        if (n < 2 || n > 32) {
            ok = false;
            return 0;
        }
        const uint64_t more = 1ull << (n - 1);
        uint64_t value = 0;
        for (unsigned shift = 0; shift < 64; shift += n - 1) {
            const uint64_t piece = fixed(n);
            if (!ok) return 0;
            value |= (piece & (more - 1)) << shift;
            if (!(piece & more)) return value;
        }
        ok = false;
        return 0;
    }
    void align32() {
        pos = (pos + 31) & ~31ull;
        if (pos > size) ok = false;
    }
};

enum : unsigned { kFixed = 1, kVbr = 2, kArray = 3, kChar6 = 4, kBlob = 5 };
struct Op {
    bool literal;
    uint64_t value;   // the literal, or the width of a fixed or VBR field
    unsigned encoding;
};
using Abbrev = std::vector<Op>;
using BlockAbbrevs = std::map<unsigned, std::vector<Abbrev>>;

bool read_abbrev(Bits& b, Abbrev* out) {
    const uint64_t count = b.vbr(5);
    if (!b.ok || count > 64) return false;
    for (uint64_t i = 0; i < count; ++i) {
        Op op{};
        op.literal = b.fixed(1) != 0;
        if (op.literal) {
            op.value = b.vbr(8);
        } else {
            op.encoding = static_cast<unsigned>(b.fixed(3));
            if (op.encoding == kFixed || op.encoding == kVbr) op.value = b.vbr(5);
            else if (op.encoding < kArray || op.encoding > kBlob) return false;
        }
        if (!b.ok) return false;
        out->push_back(op);
    }
    return true;
}

bool read_scalar(Bits& b, const Op& op, uint64_t* out) {
    static const char kChars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
    if (op.literal) *out = op.value;
    else if (op.encoding == kFixed) *out = b.fixed(static_cast<unsigned>(op.value));
    else if (op.encoding == kVbr) *out = op.value ? b.vbr(static_cast<unsigned>(op.value)) : 0;
    else if (op.encoding == kChar6) *out = static_cast<unsigned char>(kChars[b.fixed(6) & 63]);
    else return false;
    return b.ok;
}

constexpr size_t kMaxOperands = 1u << 16;

/* One abbreviated record: its code and operands, in `out`. */
bool read_record(Bits& b, const Abbrev& abbrev, std::vector<uint64_t>* out) {
    for (size_t i = 0; i < abbrev.size(); ++i) {
        const Op& op = abbrev[i];
        if (!op.literal && op.encoding == kArray) {
            if (i + 1 >= abbrev.size()) return false;
            const uint64_t length = b.vbr(6);
            const Op& element = abbrev[++i];
            if (!b.ok || length > kMaxOperands - out->size()) return false;
            for (uint64_t k = 0; k < length; ++k) {
                uint64_t value = 0;
                if (!read_scalar(b, element, &value)) return false;
                out->push_back(value);
            }
        } else if (!op.literal && op.encoding == kBlob) {
            const uint64_t length = b.vbr(6);
            b.align32();
            if (!b.ok || length > kMaxOperands - out->size() || length * 8 > b.size - b.pos) return false;
            for (uint64_t k = 0; k < length; ++k) out->push_back(b.fixed(8));
            b.align32();
            if (!b.ok) return false;
        } else {
            uint64_t value = 0;
            if (!read_scalar(b, op, &value)) return false;
            out->push_back(value);
        }
    }
    return !out->empty();
}

struct Search {
    const char* prefix;
    size_t prefix_len;
    std::string found;
    bool symtab_seen = false;
};

/* Walks one block: BLOCKINFO for the abbreviations it declares, the module for its symbol table.
   Other blocks are stepped over by their length. Returns false when the bitstream does not parse. */
bool walk(Bits& b, unsigned block, unsigned width, BlockAbbrevs& declared, Search& search, int depth) {
    std::vector<Abbrev> abbrevs;
    if (auto it = declared.find(block); it != declared.end()) abbrevs = it->second;
    unsigned target = ~0u;   // BLOCKINFO: the block the following abbreviations are for
    std::vector<uint64_t> record;
    for (;;) {
        if (block == kTop && b.size - b.pos < 32) return true;   // the end of the stream
        const uint64_t id = b.fixed(width);
        if (!b.ok) return false;
        if (id == 0) {   // END_BLOCK
            if (block == kTop) return false;
            b.align32();
            return b.ok;
        }
        if (id == 1) {   // ENTER_SUBBLOCK
            const unsigned sub = static_cast<unsigned>(b.vbr(8));
            const unsigned sub_width = static_cast<unsigned>(b.vbr(4));
            b.align32();
            const uint64_t words = b.fixed(32);
            if (!b.ok || sub_width < 2 || sub_width > 32 || words > (b.size - b.pos) / 32) return false;
            const uint64_t end = b.pos + words * 32;
            const bool wanted = sub == kBlockInfo || (block == kTop && sub == kModule) || (block == kModule && sub == kValueSymtab);
            if (wanted && depth < 4) {
                if (!walk(b, sub, sub_width, declared, search, depth + 1)) return false;
                if (block == kModule && sub == kValueSymtab) search.symtab_seen = true;
            }
            b.pos = end;
            if (!search.found.empty()) return true;
            continue;
        }
        if (id == 2) {   // DEFINE_ABBREV
            Abbrev abbrev;
            if (!read_abbrev(b, &abbrev)) return false;
            if (block == kBlockInfo) {
                if (target == ~0u) return false;
                declared[target].push_back(std::move(abbrev));
            } else {
                abbrevs.push_back(std::move(abbrev));
            }
            continue;
        }
        record.clear();
        if (id == 3) {   // UNABBREV_RECORD
            record.push_back(b.vbr(6));
            const uint64_t count = b.vbr(6);
            if (!b.ok || count > kMaxOperands) return false;
            for (uint64_t k = 0; k < count; ++k) record.push_back(b.vbr(6));
            if (!b.ok) return false;
        } else {
            if (id - 4 >= abbrevs.size() || !read_record(b, abbrevs[id - 4], &record)) return false;
        }
        const uint64_t code = record[0];
        if (block == kBlockInfo && code == kSetBid && record.size() >= 2) {
            target = static_cast<unsigned>(record[1]);
        } else if (block == kValueSymtab && code == kVstEntry && record.size() >= 2 + search.prefix_len) {
            // [value id, name characters...]
            bool match = true;
            for (size_t k = 0; match && k < search.prefix_len; ++k) {
                match = record[2 + k] == static_cast<unsigned char>(search.prefix[k]);
            }
            if (match) {
                for (size_t k = 2; k < record.size() && search.found.size() < 96; ++k) {
                    const uint64_t ch = record[k];
                    search.found.push_back(ch >= 0x20 && ch < 0x7F ? static_cast<char>(ch) : '?');
                }
                return true;
            }
        }
    }
}

} // namespace

BxDxilNames bx_dxil_find_name(const uint8_t* bitcode, size_t size, const char* prefix, char* first, size_t first_size) {
    if (first && first_size) first[0] = '\0';
    if (!bitcode || size < 8 || !prefix || !prefix[0]) return BxDxilNames::Unreadable;
    static const uint8_t kMagic[4] = {'B', 'C', 0xC0, 0xDE};
    if (std::memcmp(bitcode, kMagic, 4) != 0) return BxDxilNames::Unreadable;
    Bits bits{bitcode, static_cast<uint64_t>(size) * 8};
    bits.pos = 32;
    BlockAbbrevs declared;
    Search search{prefix, std::strlen(prefix), {}, false};
    if (!walk(bits, kTop, 2, declared, search, 0)) return BxDxilNames::Unreadable;
    if (!search.found.empty()) {
        if (first && first_size) {
            std::strncpy(first, search.found.c_str(), first_size - 1);
            first[first_size - 1] = '\0';
        }
        return BxDxilNames::Found;
    }
    return search.symtab_seen ? BxDxilNames::None : BxDxilNames::Unreadable;
}
