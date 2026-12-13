//
// Created by Giuseppe Francione on 11/06/26.
//

#include "../../include/lua_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include <fstream>
#include <vector>
#include <stdexcept>
#include <cstring>
#include <cstdint>

/**
 * @file lua_processor.cpp
 * @brief Lossless debug-info stripper for Lua 5.1, 5.2, and 5.3 compiled bytecode.
 *
 * Lua bytecode layout (all integers are little-endian in standard builds):
 *
 *   File header (12 bytes for 5.1, 18 bytes for 5.2, variable for 5.3):
 *     4 bytes  magic  \x1BLua
 *     1 byte   version  (0x51 = 5.1, 0x52 = 5.2, 0x53 = 5.3)
 *     ...rest of header (version-specific, we skip over it)
 *
 *   Followed by exactly one top-level function prototype.
 *
 * Function prototype layout (Lua 5.1):
 *   string  source name
 *   int32   line defined
 *   int32   last line defined
 *   uint8   num upvalues
 *   uint8   num params
 *   uint8   is_vararg
 *   uint8   max stack size
 *   int32   size_code  → size_code * 4 bytes of opcodes
 *   int32   size_const → constants (type-tagged)
 *   int32   size_proto → nested prototypes (recursive)
 *   --- debug section (stripped) ---
 *   int32   size_lineinfo → size_lineinfo * 4 bytes
 *   int32   size_locvars  → per entry: string name + int32 startpc + int32 endpc
 *   int32   size_upvalues → per entry: string name
 *
 * Function prototype layout (Lua 5.2) -- note the source name is NOT first
 * here (unlike 5.1/5.3): it was moved into the debug section for this
 * version only, then moved back out again in 5.3:
 *   int32   line defined
 *   int32   last line defined
 *   uint8   num params
 *   uint8   is_vararg
 *   uint8   max stack size
 *   int32   size_code
 *   int32   size_const → constants (type-tagged); size_proto → nested
 *           prototypes (recursive) is read as part of the same step
 *   int32   size_upval (upvalue descriptors, NOT names)
 *   --- debug section ---
 *   string  source name
 *   int32   size_lineinfo
 *   int32   size_locvars
 *   int32   size_upvalnames
 *
 * Function prototype layout (Lua 5.3): same layout as 5.2, except the source
 * name moves back to being the very first field again (like 5.1), and the
 * upvalue descriptor includes an "instack" byte and an "idx" byte. Also,
 * right after the file header and before the top-level prototype,
 * luaU_undump() reads one extra byte: the main chunk's upvalue count
 * (structural, not debug info -- copied verbatim, not stripped).
 *
 * In every version the "string" type is:
 *   5.1/5.2: size_t length (includes NUL), then `length` bytes (or 0 = nil/empty).
 *            `size_t` here is the COMPILING MACHINE's native width, as declared
 *            in the file header (byte offset 8) -- 8 bytes on any standard
 *            64-bit build, not a portable fixed 4 bytes.
 *   5.3:     uint8 length+1 if < 0xFF (0 = nil), else 0xFF + native-size_t
 *            length+1; then `length` bytes (no NUL). Note the "+1": the
 *            encoded value must be decremented by one to get the real length.
 *
 * Strategy: we parse each prototype recursively, copy everything except the
 * three debug sections (lineinfo, locvars, upvalue names), replacing their
 * size fields with 0.
 */

namespace chisel {

namespace {

// ─── version tags ────────────────────────────────────────────────────────────
constexpr uint8_t kLuaMagic[4] = { 0x1B, 'L', 'u', 'a' };
constexpr uint8_t kVer51 = 0x51;
constexpr uint8_t kVer52 = 0x52;
constexpr uint8_t kVer53 = 0x53;

// ─── reader/writer helpers ────────────────────────────────────────────────────

// bytecode that doesn't parse: the file is left as it is with a warning
class DamagedLua final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class ByteReader {
public:
    explicit ByteReader(const std::vector<uint8_t>& buf) : buf_(buf), pos_(0) {}

    uint8_t read_u8() {
        if (pos_ >= buf_.size()) throw DamagedLua("unexpected end of file");
        return buf_[pos_++];
    }

    uint32_t read_u32() {
        return read_le32(take(4));
    }

    uint64_t read_u64() {
        return read_le64(take(8));
    }

    // compared without adding: a size near 2^64 would wrap pos_ back into the buffer
    void skip(const std::uint64_t n) {
        if (n > buf_.size() - pos_) throw DamagedLua("unexpected end of file");
        pos_ += static_cast<std::size_t>(n);
    }

    /**
     * @brief Bounds-checks and returns a pointer to the next n bytes, advancing past them.
     *
     * Any raw memcpy/insert of a size read from the file (opcode/constant/string
     * bytes) must go through this rather than ptr()+skip() separately, so a
     * corrupted or desynced size field fails cleanly here instead of driving an
     * out-of-bounds read in the caller.
     */
    const uint8_t* take(const std::uint64_t n) {
        if (n > buf_.size() - pos_) throw DamagedLua("unexpected end of file");
        const uint8_t* p = buf_.data() + pos_;
        pos_ += static_cast<std::size_t>(n);
        return p;
    }

    [[nodiscard]] const uint8_t* ptr() const { return buf_.data() + pos_; }
    [[nodiscard]] std::size_t remaining() const { return buf_.size() - pos_; }
    [[nodiscard]] std::size_t pos() const { return pos_; }

private:
    const std::vector<uint8_t>& buf_;
    std::size_t pos_;
};

class ByteWriter {
public:
    std::vector<uint8_t> buf;

    void write_u8(const uint8_t v) { buf.push_back(v); }

    void write_u32(const uint32_t v) {
        write_le_bytes(v, 4);
    }

    void write_le_bytes(const uint64_t v, const int n) {
        buf.resize(buf.size() + static_cast<std::size_t>(n));
        write_le(buf.data() + buf.size() - static_cast<std::size_t>(n), v, n);
    }

    void write_bytes(const uint8_t* p, const std::size_t n) {
        buf.insert(buf.end(), p, p + n);
    }
};

// ─── Lua 5.1 / 5.2 / 5.3 string reading ─────────────────────────────────────
//
// size_t_width is the file header's declared sizeof(size_t) (4 or 8) for the
// machine that compiled the bytecode -- 8 on any standard 64-bit build. Every
// string length prefix in 5.1/5.2 (and the 5.3 long-string 0xFF case) is that
// many bytes, not a portable fixed width.

uint64_t read_sized(ByteReader& r, const int size_t_width) {
    return size_t_width == 8 ? r.read_u64() : static_cast<uint64_t>(r.read_u32());
}

void write_sized(ByteWriter& w, const uint64_t v, const int size_t_width) {
    w.write_le_bytes(size_t_width == 8 ? v : static_cast<uint32_t>(v), size_t_width == 8 ? 8 : 4);
}

/**
 * @brief Read and discard a Lua 5.1/5.2 string (used for stripped debug strings).
 */
void skip_lua_string_51(ByteReader& r, const int size_t_width) {
    const uint64_t len = read_sized(r, size_t_width);
    if (len > 0) r.skip(len);
}

/**
 * @brief Read and discard a Lua 5.3 string (used for stripped debug strings).
 */
void skip_lua_string_53(ByteReader& r, const int size_t_width) {
    uint64_t size = r.read_u8();
    if (size == 0xFF) size = read_sized(r, size_t_width);
    if (size == 0) return; // nil string
    r.skip(size - 1); // encoded value is length+1
}

/**
 * @brief Read a Lua 5.1/5.2 string and copy it to writer (for non-debug strings).
 */
void copy_lua_string_51(ByteReader& r, ByteWriter& w, const int size_t_width) {
    const uint64_t len = read_sized(r, size_t_width);
    write_sized(w, len, size_t_width);
    if (len > 0) {
        const uint8_t* bytes = r.take(len); // checked in 64 bits before narrowing
        w.write_bytes(bytes, static_cast<std::size_t>(len));
    }
}

/**
 * @brief Read a Lua 5.3 string and copy it to writer.
 */
void copy_lua_string_53(ByteReader& r, ByteWriter& w, const int size_t_width) {
    uint64_t size = r.read_u8();
    w.write_u8(static_cast<uint8_t>(size));
    if (size == 0xFF) {
        size = read_sized(r, size_t_width);
        write_sized(w, size, size_t_width);
    }
    if (size == 0) return; // nil string
    const uint8_t* bytes = r.take(size - 1); // encoded value is length+1
    w.write_bytes(bytes, static_cast<std::size_t>(size - 1));
}

// luac's parser stops at 200 nested C levels, so functions nested deeper mean a damaged file
constexpr int kMaxProtoDepth = 1000;

// ─── prototype parser (5.1, 5.2, 5.3) ─────────────────────────────────────────

struct LuaLayout {
    uint8_t version;   ///< kVer51, kVer52 or kVer53
    int size_t_width;  ///< the header's sizeof(size_t), 4 or 8
};

// 5.3 strings carry their length plus one in a byte (0xFF: in a size_t), 0 for none; 5.1/5.2 a size_t length
void skip_lua_string(ByteReader& r, const LuaLayout& f) {
    if (f.version == kVer53) {
        skip_lua_string_53(r, f.size_t_width);
    } else {
        skip_lua_string_51(r, f.size_t_width);
    }
}

void write_empty_lua_string(ByteWriter& w, const LuaLayout& f) {
    if (f.version == kVer53) {
        w.write_u8(0);
    } else {
        write_sized(w, 0, f.size_t_width);
    }
}

void copy_upvalue_descriptors(ByteReader& r, ByteWriter& w) {
    const uint32_t size_upval = r.read_u32();
    w.write_u32(size_upval);
    for (uint32_t i = 0; i < size_upval; ++i) {
        w.write_u8(r.read_u8()); // instack
        w.write_u8(r.read_u8()); // idx
    }
}

void parse_proto(ByteReader& r, ByteWriter& w, const LuaLayout& f, int depth = 0);

void copy_nested_protos(ByteReader& r, ByteWriter& w, const LuaLayout& f, const int depth) {
    const uint32_t size_proto = r.read_u32();
    w.write_u32(size_proto);
    for (uint32_t i = 0; i < size_proto; ++i) {
        parse_proto(r, w, f, depth + 1);
    }
}

/**
 * @brief Copies one function prototype with its debug information (source name, line info, local and upvalue
 *        names) dropped, following each version's lundump.c: 5.2 keeps the source name in the debug section
 *        and its upvalue descriptors after the nested functions, 5.3 before them, and 5.1 has none but an upvalue
 *        count in the header.
 */
void parse_proto(ByteReader& r, ByteWriter& w, const LuaLayout& f, const int depth) {
    if (depth > kMaxProtoDepth) throw DamagedLua("functions nested too deeply");
    const bool v51 = f.version == kVer51;
    const bool v52 = f.version == kVer52;
    const bool v53 = f.version == kVer53;

    // source name, emptied
    if (!v52) {
        skip_lua_string(r, f);
        write_empty_lua_string(w, f);
    }

    // line defined, last line defined, zeroed
    r.read_u32(); r.read_u32();
    w.write_u32(0); w.write_u32(0);

    // (5.1: num_upvalues,) num_params, is_vararg, max_stack_size
    for (int i = 0; i < (v51 ? 4 : 3); ++i) w.write_u8(r.read_u8());

    // instruction list
    const uint32_t size_code = r.read_u32();
    w.write_u32(size_code);
    w.write_bytes(r.take(std::uint64_t{size_code} * 4), std::size_t{size_code} * 4);

    // constant list
    const uint32_t size_const = r.read_u32();
    w.write_u32(size_const);
    for (uint32_t i = 0; i < size_const; ++i) {
        const uint8_t tag = r.read_u8();
        w.write_u8(tag);
        if (tag == 0) continue; // nil
        if (tag == 1) { // boolean
            w.write_u8(r.read_u8());
        } else if (tag == 3 || (v53 && tag == 19)) { // double, 5.3 integer
            w.write_bytes(r.take(8), 8);
        } else if (tag == 4 || (v53 && tag == 20)) { // string, 5.3 long string
            if (v53) {
                copy_lua_string_53(r, w, f.size_t_width);
            } else {
                copy_lua_string_51(r, w, f.size_t_width);
            }
        } else {
            throw DamagedLua("unknown Lua " + std::to_string(f.version >> 4) + "." + std::to_string(f.version & 0xF) +
                             " constant type " + std::to_string(tag));
        }
    }

    if (v53) copy_upvalue_descriptors(r, w);
    copy_nested_protos(r, w, f, depth);
    if (v52) copy_upvalue_descriptors(r, w);

    // debug section, stripped
    if (v52) {
        skip_lua_string(r, f);
        write_empty_lua_string(w, f);
    }

    const uint32_t size_lineinfo = r.read_u32();
    r.skip(std::uint64_t{size_lineinfo} * 4);
    w.write_u32(0);

    const uint32_t size_locvars = r.read_u32();
    for (uint32_t i = 0; i < size_locvars; ++i) {
        skip_lua_string(r, f);
        r.skip(8); // startpc + endpc
    }
    w.write_u32(0);

    const uint32_t size_upnames = r.read_u32();
    for (uint32_t i = 0; i < size_upnames; ++i) {
        skip_lua_string(r, f);
    }
    w.write_u32(0);
}

// ─── detect if data is Lua bytecode ──────────────────────────────────────────

bool is_lua_bytecode(const std::vector<uint8_t>& data) {
    return data.size() >= 5
        && data[0] == kLuaMagic[0]
        && data[1] == kLuaMagic[1]
        && data[2] == kLuaMagic[2]
        && data[3] == kLuaMagic[3]
        && (data[4] == kVer51 || data[4] == kVer52 || data[4] == kVer53);
}

/**
 * @brief Returns the byte offset past the file header (to the first prototype).
 *
 * Header sizes:
 *   5.1 — 12 bytes: magic(4) + version(1) + format(1) + endian(1) + int_size(1) +
 *                   size_t_size(1) + instr_size(1) + number_size(1) + integral_flag(1)
 *   5.2 — 18 bytes: magic(4) + version(1) + format(1) + endian(1) + int_size(1) +
 *                   size_t_size(1) + instr_size(1) + number_size(1) + integral_flag(1) +
 *                   LUAC_TAIL(6)
 *   5.3 — 33 bytes: magic(4) + version(1) + format(1) + LUAC_DATA(6) + int_size(1) +
 *                   size_t_size(1) + instr_size(1) + integer_size(1) + number_size(1) +
 *                   sample_int(8) + sample_float(8)
 */
size_t header_size(const uint8_t version) {
    switch (version) {
        case kVer51: return 12;
        case kVer52: return 18;
        case kVer53: return 33;
        default:     return 0;
    }
}

/**
 * @brief Returns the declared sizeof(size_t) (4 or 8) of the machine that
 * compiled this bytecode -- string length prefixes use this width, not a
 * fixed one. Byte offset 8 for 5.1/5.2, offset 13 for 5.3 (verified against
 * the reference luaU_header()/checkHeader() implementations).
 */
int read_size_t_width(const std::vector<uint8_t>& data, const uint8_t version) {
    switch (version) {
        case kVer51:
        case kVer52:
            return data.size() > 8 ? data[8] : 4;
        case kVer53:
            return data.size() > 13 ? data[13] : 8;
        default:
            return 4;
    }
}

/**
 * @brief Strip debug info from a loaded Lua bytecode buffer.
 * @return Stripped bytecode, or empty vector if not a recognised Lua file.
 */
std::vector<uint8_t> strip_debug(const std::vector<uint8_t>& in) {
    if (!is_lua_bytecode(in)) return {};

    const uint8_t version = in[4];
    const std::size_t hdr = header_size(version);
    if (hdr == 0 || in.size() < hdr) return {};

    const int size_t_width = read_size_t_width(in, version);
    if (size_t_width != 4 && size_t_width != 8) return {}; // unsupported platform width

    ByteReader r(in);
    ByteWriter w;

    // Copy the file header verbatim
    w.write_bytes(in.data(), hdr);
    r.skip(hdr);

    // 5.3 only: luaU_undump() reads one extra byte right after the header --
    // the top-level closure's upvalue count (LoadByte, before LoadFunction) --
    // that 5.1/5.2 don't have. It's structural, not debug info: copy it verbatim.
    if (version == kVer53) {
        w.write_u8(r.read_u8());
    }

    // Parse & strip the top-level prototype
    parse_proto(r, w, LuaLayout{.version = version, .size_t_width = size_t_width});

    return std::move(w.buf);
}

} // namespace

// ─── IProcessor interface ─────────────────────────────────────────────────────

void LuaProcessor::recompress(const std::filesystem::path& input_path,
                               const std::filesystem::path& output_path,
                               const ProcessingOptions& /*options*/) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input_path.string(), get_name());

    const auto in_data = read_file(input_path);

    if (!is_lua_bytecode(in_data)) {
        // Not compiled bytecode — could be Lua source; leave untouched.
        Logger::log(LogLevel::Debug, "Not a compiled Lua bytecode file, skipping", get_name());
        if (!write_file(output_path, in_data))
            throw std::runtime_error("LuaProcessor: failed to write output");
        return;
    }

    std::vector<uint8_t> out_data;
    try {
        out_data = strip_debug(in_data);
    } catch (const DamagedLua& e) {
        Logger::log(LogLevel::Warning, "Damaged Lua bytecode (" + std::string(e.what()) + "), left as is: " + input_path.string(), get_name());
        if (!write_file(output_path, in_data))
            throw std::runtime_error("LuaProcessor: failed to write output");
        return;
    }
    if (out_data.empty()) {
        Logger::log(LogLevel::Warning, "Lua debug strip returned empty result, keeping original", get_name());
        if (!write_file(output_path, in_data))
            throw std::runtime_error("LuaProcessor: failed to write output");
        return;
    }

    if (!write_file(output_path, out_data))
        throw std::runtime_error("LuaProcessor: failed to write output to " + output_path.string());

    Logger::log(LogLevel::Debug,
        "Lua debug stripped: " + std::to_string(in_data.size()) +
        " → " + std::to_string(out_data.size()) + " bytes",
        get_name());
}

bool LuaProcessor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    // After stripping, both files must produce the same bytecode.
    // We strip both and compare the results, ignoring any leftover debug data.
    try {
        const auto da = read_file(a);
        const auto db = read_file(b);

        if (!is_lua_bytecode(da) || !is_lua_bytecode(db)) {
            // Fall back to byte comparison for non-bytecode files.
            return da == db;
        }

        const auto sa = strip_debug(da);
        const auto sb = strip_debug(db);
        return !sa.empty() && sa == sb;
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Error, std::string("raw_equal failed: ") + e.what(), get_name());
        return false;
    }
}

} // namespace chisel
