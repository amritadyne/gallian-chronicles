// Voices from another release's disc (2026-11-24): a Japanese dub for the
// European and North American releases, or English voices for the Japanese one.
//
// The game's spoken lines are CRI ADX recordings in one AFS archive on the
// disc, PSP_GAME/USRDIR/STREAM/OD_VOICE.AFS (Europe: 5,257 of them, about
// 150 MB). The game reads the archive's own table of contents when it opens
// it (CRI ADXF), and finds each line by its index in that table.
//
// An AFS archive: "AFS\0", the number of entries, then each entry's offset and
// size (32-bit little-endian), then the offset and size of a table of names
// (48 bytes per entry, the name in the first 32, e.g. "100020010.adx").
// Entries start on 2048-byte boundaries.
//
// With the option on, the game reads an archive built from the two discs
// instead of its own: this release's table, in its order, each entry taken
// from the other disc's archive when that has an entry of the same name, and
// this release's own recording when it hasn't. Lines are matched by name, not
// by position, so a recording the other release lacks keeps this release's
// voice rather than playing the wrong line. Nothing is copied or written: the
// archive is laid out once from the two tables (a few hundred KB), and each
// read is served from whichever disc image holds those bytes.
//
// The movies (PSP_GAME/USRDIR/MOVIE/MVnn.PMF) carry their own voices. With the
// option on, a movie keeps this release's picture and gets the other disc's
// sound (owner, 2026-11-24: the whole other movie brought its picture too).
// A PSMF movie: a 2048-byte header (its size at +8, big-endian), then 2048-byte
// MPEG program stream packs, each one packet: video (stream 0xE0), the system
// header (0xBB) or ATRAC3plus sound (private stream 0xBD, sub-stream 0), each
// sound packet with its time stamp, in time order. The game reads the file in
// order and hands it to sceMpeg. The movie the game reads is this release's
// file with its sound packets replaced, in order, by the other disc's, each
// time stamp moved by the difference between the two movies' first ones. Video
// packets stay where they are, so the header's entry points stay right. When
// the two sounds are not in the same format (the ATRAC3plus frame header
// differs) or a file is not laid out like this, the movie is left alone. When
// the other movie has fewer sound packets, the last slots keep this release's.

#include "vc2_voice.hpp"

#include "vc2_settings.hpp"
#include "kernel/iso_image.hpp"
#include "settings/settings.hpp"
#include "portablekit/hle_extension.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace portablekit::vc2 {
namespace {

constexpr const char *kVoiceArchive = "PSP_GAME/USRDIR/STREAM/OD_VOICE.AFS";
constexpr const char *kMovieFolder = "PSP_GAME/USRDIR/MOVIE/";
constexpr std::uint64_t kSector = 2048u;
constexpr std::size_t kNameRecord = 48u;
constexpr std::size_t kNameLength = 32u;
constexpr std::uint32_t kMaxEntries = 200000u;

std::uint64_t align(std::uint64_t value) { return (value + kSector - 1u) / kSector * kSector; }

std::uint32_t le32(const std::uint8_t *p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u) |
           (static_cast<std::uint32_t>(p[2]) << 16u) | (static_cast<std::uint32_t>(p[3]) << 24u);
}

void put32(std::uint8_t *p, std::uint64_t value) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(value >> (8 * i));
}

std::string upper(std::string text) {
    for (char &c : text) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return text;
}

// Reads `length` bytes at `offset` of one archive; fewer at its end.
using Reader = std::function<std::size_t(std::uint64_t offset, std::uint8_t *destination, std::size_t length)>;

// One archive's table: entries and their names.
struct Archive {
    struct Entry {
        std::uint64_t offset{};
        std::uint64_t size{};
        std::string name;
    };
    std::vector<Entry> entries;
    std::uint64_t names_offset{};
    std::uint64_t names_size{};
    std::uint64_t first_offset{};  // where the first entry starts (the header's room)
};

std::optional<Archive> read_archive(const Reader &read, std::uint64_t file_size, std::string &why) {
    std::array<std::uint8_t, 8> head{};
    if (read(0u, head.data(), head.size()) != head.size() || std::memcmp(head.data(), "AFS\0", 4) != 0) {
        why = "not an AFS archive";
        return std::nullopt;
    }
    const std::uint32_t count = le32(head.data() + 4);
    if (count == 0u || count > kMaxEntries) {
        why = "entry count " + std::to_string(count);
        return std::nullopt;
    }
    std::vector<std::uint8_t> table(static_cast<std::size_t>(count) * 8u + 8u);
    if (read(8u, table.data(), table.size()) != table.size()) {
        why = "table of contents cut short";
        return std::nullopt;
    }
    Archive archive;
    archive.entries.resize(count);
    archive.first_offset = file_size;
    for (std::uint32_t i = 0; i < count; ++i) {
        auto &entry = archive.entries[i];
        entry.offset = le32(table.data() + i * 8u);
        entry.size = le32(table.data() + i * 8u + 4u);
        if (entry.offset + entry.size > file_size) {
            why = "entry " + std::to_string(i) + " lies past the end";
            return std::nullopt;
        }
        archive.first_offset = std::min(archive.first_offset, entry.offset);
    }
    archive.names_offset = le32(table.data() + count * 8u);
    archive.names_size = le32(table.data() + count * 8u + 4u);
    if (archive.names_offset == 0u || archive.names_size < static_cast<std::uint64_t>(count) * kNameRecord ||
        archive.names_offset + archive.names_size > file_size) {
        why = "no table of names";
        return std::nullopt;
    }
    std::vector<std::uint8_t> names(static_cast<std::size_t>(count) * kNameRecord);
    if (read(archive.names_offset, names.data(), names.size()) != names.size()) {
        why = "table of names cut short";
        return std::nullopt;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const char *name = reinterpret_cast<const char *>(names.data() + i * kNameRecord);
        archive.entries[i].name = upper(std::string(name, std::find(name, name + kNameLength, '\0')));
    }
    return archive;
}

// The archive the game reads: where each part of it comes from.
struct Layout {
    enum class From : std::uint8_t { Header, Own, Other };
    struct Part {
        std::uint64_t start{};   // in the built archive
        std::uint64_t length{};
        From from{};
        std::uint64_t source{};  // offset in the source archive (Header: in `header`)
    };
    std::vector<std::uint8_t> header;
    std::vector<Part> parts;  // in order of start; the gaps between them read as zeros
    std::uint64_t size{};
    std::size_t replaced{};
    std::size_t total{};
    std::vector<std::string> kept;  // this release's lines the voice disc lacks
};

std::shared_ptr<const Layout> build_layout(const Archive &own, const Archive &other) {
    std::unordered_map<std::string, const Archive::Entry *> by_name;
    by_name.reserve(other.entries.size());
    for (const auto &entry : other.entries)
        if (!entry.name.empty()) by_name.emplace(entry.name, &entry);

    auto layout = std::make_shared<Layout>();
    const std::size_t count = own.entries.size();
    layout->total = count;
    const std::uint64_t header_size = std::max<std::uint64_t>(align(8u + count * 8u + 8u), own.first_offset);
    layout->header.assign(static_cast<std::size_t>(header_size), 0u);
    std::memcpy(layout->header.data(), "AFS\0", 4);
    put32(layout->header.data() + 4, count);
    layout->parts.push_back({0u, header_size, Layout::From::Header, 0u});

    std::uint64_t cursor = header_size;
    for (std::size_t i = 0; i < count; ++i) {
        const auto &entry = own.entries[i];
        const auto found = entry.name.empty() ? by_name.end() : by_name.find(entry.name);
        const bool from_other = found != by_name.end();
        const std::uint64_t size = from_other ? found->second->size : entry.size;
        const std::uint64_t source = from_other ? found->second->offset : entry.offset;
        if (from_other) ++layout->replaced;
        else layout->kept.push_back(entry.name);
        put32(layout->header.data() + 8 + i * 8, cursor);
        put32(layout->header.data() + 12 + i * 8, size);
        if (size != 0u) layout->parts.push_back({cursor, size, from_other ? Layout::From::Other : Layout::From::Own, source});
        cursor = align(cursor + size);
    }
    // The names, as this release has them.
    put32(layout->header.data() + 8 + count * 8, cursor);
    put32(layout->header.data() + 12 + count * 8, own.names_size);
    layout->parts.push_back({cursor, own.names_size, Layout::From::Own, own.names_offset});
    layout->size = align(cursor + own.names_size);
    return layout;
}

// The other disc: its image and where its archive is in it.
struct OtherDisc {
    std::unique_ptr<IsoImage> image;
    std::uint64_t start{};
    std::uint64_t size{};
    std::filesystem::path path;

    std::size_t read(std::uint64_t offset, std::uint8_t *destination, std::size_t length) {
        return read_at(start, size, offset, destination, length);
    }
    // Any file on this disc, given where it starts and its size.
    std::size_t read_at(std::uint64_t file_start, std::uint64_t file_size, std::uint64_t offset,
                        std::uint8_t *destination, std::size_t length) {
        if (!image || offset >= file_size) return 0u;
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(length, file_size - offset));
        return image->read(file_start + offset, std::span<std::uint8_t>(destination, count));
    }
};

// A movie with this release's picture and the other disc's sound.
struct MovieMix {
    std::uint64_t size{};
    std::vector<std::int64_t> donor;  // per pack of this release's file: the other file's pack offset, or -1
    std::int64_t pts_shift{};         // added to each replaced packet's time stamp
    std::size_t replaced{};
    std::size_t slots{};
};

constexpr std::size_t kPack = 2048u;

// A pack's packet: where its stream id and header are (offsets into the pack).
struct Packet {
    std::size_t at{};  // the packet start code
    std::uint8_t stream{};
    bool has_pts{};
    std::size_t pts_at{};
    std::size_t payload{};  // the first payload byte (after the PES header)
};

std::optional<Packet> packet_of(const std::uint8_t *pack) {
    if (pack[0] != 0u || pack[1] != 0u || pack[2] != 1u || pack[3] != 0xBAu) return std::nullopt;
    Packet packet;
    packet.at = 14u + (pack[13] & 7u);
    const std::uint8_t *q = pack + packet.at;
    if (packet.at + 9u > kPack || q[0] != 0u || q[1] != 0u || q[2] != 1u) return std::nullopt;
    packet.stream = q[3];
    if (packet.stream == 0xBBu) return packet;
    packet.has_pts = (q[7] & 0x80u) != 0u;
    packet.pts_at = packet.at + 9u;
    packet.payload = packet.at + 9u + q[8];
    if (packet.payload + 8u > kPack) return std::nullopt;
    return packet;
}

std::int64_t read_pts(const std::uint8_t *p) {
    return (static_cast<std::int64_t>((p[0] >> 1) & 7u) << 30) | (static_cast<std::int64_t>(p[1]) << 22) |
           (static_cast<std::int64_t>(p[2] >> 1) << 15) | (static_cast<std::int64_t>(p[3]) << 7) | (p[4] >> 1);
}

void write_pts(std::uint8_t *p, std::int64_t pts) {
    pts &= (std::int64_t{1} << 33) - 1;
    p[0] = static_cast<std::uint8_t>((p[0] & 0xF0u) | ((pts >> 29) & 0x0Eu) | 1u);
    p[1] = static_cast<std::uint8_t>(pts >> 22);
    p[2] = static_cast<std::uint8_t>(((pts >> 14) & 0xFEu) | 1u);
    p[3] = static_cast<std::uint8_t>(pts >> 7);
    p[4] = static_cast<std::uint8_t>(((pts << 1) & 0xFEu) | 1u);
}

// One movie's sound packets: their pack offsets, the first time stamp and the
// first ATRAC3plus frame header. Empty when the file isn't laid out as above.
struct SoundTrack {
    std::vector<std::uint64_t> packs;
    std::optional<std::int64_t> first_pts;
    std::array<std::uint8_t, 4> frame{};
    bool frame_found{};
    bool ok{};
};

SoundTrack scan_movie(const Reader &read, std::uint64_t size) {
    SoundTrack track;
    std::array<std::uint8_t, 16> head{};
    if (read(0u, head.data(), head.size()) != head.size() || std::memcmp(head.data(), "PSMF", 4) != 0) return track;
    const std::uint64_t start = (static_cast<std::uint64_t>(head[8]) << 24) | (head[9] << 16) | (head[10] << 8) | head[11];
    if (start == 0u || start % kPack != 0u || start >= size) return track;
    std::vector<std::uint8_t> chunk(kPack * 256u);
    for (std::uint64_t offset = start; offset < size;) {
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(chunk.size(), size - offset));
        if (read(offset, chunk.data(), want) != want) return track;
        for (std::size_t at = 0; at + kPack <= want; at += kPack) {
            const std::uint8_t *pack = chunk.data() + at;
            const auto packet = packet_of(pack);
            if (!packet) return track;
            if (packet->stream != 0xBDu) continue;
            track.packs.push_back(offset + at);
            if (!track.first_pts && packet->has_pts) track.first_pts = read_pts(pack + packet->pts_at);
            if (!track.frame_found) {
                // The first ATRAC3plus frame header (sync 0x0FD0 and its two parameter bytes).
                for (std::size_t i = packet->payload; i + 4u <= kPack; ++i)
                    if (pack[i] == 0x0Fu && pack[i + 1] == 0xD0u) {
                        std::memcpy(track.frame.data(), pack + i, 4u);
                        track.frame_found = true;
                        break;
                    }
            }
        }
        offset += want;
    }
    track.ok = !track.packs.empty() && track.first_pts && track.frame_found;
    return track;
}

class MovieFile final : public hle_extension::FileFilter {
public:
    MovieFile(std::shared_ptr<const MovieMix> mix, hle_extension::DiscFileReader own, std::shared_ptr<OtherDisc> disc,
              std::uint64_t donor_start, std::uint64_t donor_size)
        : mix_(std::move(mix)), own_(std::move(own)), disc_(std::move(disc)), donor_start_(donor_start),
          donor_size_(donor_size) {}

    [[nodiscard]] std::uint64_t size() const override { return mix_->size; }

    std::size_t read(std::uint64_t offset, std::uint8_t *destination, std::size_t length) override {
        if (offset >= mix_->size) return 0u;
        length = static_cast<std::size_t>(std::min<std::uint64_t>(length, mix_->size - offset));
        const std::size_t got = own_(offset, destination, length);
        // Replaced packs inside the range: the other movie's packet, retimed.
        const std::uint64_t first = offset / kPack;
        const std::uint64_t last = (offset + got + kPack - 1u) / kPack;
        std::array<std::uint8_t, kPack> pack{};
        for (std::uint64_t index = first; index < last && index < mix_->donor.size(); ++index) {
            const std::int64_t from = mix_->donor[index];
            if (from < 0) continue;
            if (disc_->read_at(donor_start_, donor_size_, static_cast<std::uint64_t>(from), pack.data(), kPack) != kPack)
                continue;
            if (const auto packet = packet_of(pack.data()); packet && packet->has_pts)
                write_pts(pack.data() + packet->pts_at, read_pts(pack.data() + packet->pts_at) + mix_->pts_shift);
            const std::uint64_t pack_start = index * kPack;
            const std::uint64_t from_byte = std::max(pack_start, offset);
            const std::uint64_t to_byte = std::min(pack_start + kPack, offset + got);
            std::memcpy(destination + (from_byte - offset), pack.data() + (from_byte - pack_start),
                        static_cast<std::size_t>(to_byte - from_byte));
        }
        return got;
    }

private:
    std::shared_ptr<const MovieMix> mix_;
    hle_extension::DiscFileReader own_;
    std::shared_ptr<OtherDisc> disc_;
    std::uint64_t donor_start_{};
    std::uint64_t donor_size_{};
};

class VoiceArchive final : public hle_extension::FileFilter {
public:
    VoiceArchive(std::shared_ptr<const Layout> layout, hle_extension::DiscFileReader own,
                 std::shared_ptr<OtherDisc> other)
        : layout_(std::move(layout)), own_(std::move(own)), other_(std::move(other)) {}

    [[nodiscard]] std::uint64_t size() const override { return layout_->size; }

    std::size_t read(std::uint64_t offset, std::uint8_t *destination, std::size_t length) override {
        const auto &parts = layout_->parts;
        std::size_t done = 0u;
        while (done < length && offset < layout_->size) {
            // The part holding this byte: the last one starting at or before it.
            auto next = std::upper_bound(parts.begin(), parts.end(), offset,
                                         [](std::uint64_t at, const Layout::Part &part) { return at < part.start; });
            const Layout::Part *part = next == parts.begin() ? nullptr : &*(next - 1);
            const std::uint64_t limit = next == parts.end() ? layout_->size : next->start;
            std::size_t step;
            if (part != nullptr && offset < part->start + part->length) {
                const std::uint64_t within = offset - part->start;
                step = static_cast<std::size_t>(std::min<std::uint64_t>(length - done, part->length - within));
                std::size_t got = 0u;
                switch (part->from) {
                case Layout::From::Header:
                    std::memcpy(destination + done, layout_->header.data() + within, step);
                    got = step;
                    break;
                case Layout::From::Own: got = own_(part->source + within, destination + done, step); break;
                case Layout::From::Other: got = other_->read(part->source + within, destination + done, step); break;
                }
                if (got < step) std::memset(destination + done + got, 0, step - got);
            } else {
                // Padding between parts.
                step = static_cast<std::size_t>(std::min<std::uint64_t>(length - done, limit - offset));
                std::memset(destination + done, 0, step);
            }
            done += step;
            offset += step;
        }
        return done;
    }

private:
    std::shared_ptr<const Layout> layout_;
    hle_extension::DiscFileReader own_;
    std::shared_ptr<OtherDisc> other_;
};

// The battle voices (2026-12-09, GitHub issue #8): a unit's short shouts in
// battle are not in OD_VOICE.AFS but in ODIN.CPK, 123 packs OD_VOICE_0001.MVP
// .. OD_VOICE_0123.MVP ("OMVP", five ADX clips each, stored in the game's file
// cipher). With the option on, the game reads ODIN.CPK as it is, except that
// its file list (the TOC) sends each pack the voice disc's CPK also has to
// that disc's copy, appended after the end of this release's file. The packs
// are taken as stored (cipher and all); each carries its own key.
//
// A CPK: a "CPK " chunk (16 bytes, then a CRI @UTF table: TocOffset,
// ContentOffset, ItocOffset, ...), then a "TOC " chunk whose @UTF table has a
// row per file (DirName, FileName, FileSize, ExtractSize, FileOffset). An
// @UTF table may be stored XORed with CRI's mask (m = 0x655F, m *= 0x4115).
// FileOffset counts from the TOC or from the content (whichever holds the
// files: found by looking). Only archives with a TOC are handled (VC2's has
// no ITOC).

constexpr const char *kCpkArchive = "PSP_GAME/USRDIR/ODIN.CPK";
constexpr const char *kBattleVoicePrefix = "OD_VOICE_";

std::uint32_t be32(const std::uint8_t *p) {
    return (static_cast<std::uint32_t>(p[0]) << 24u) | (static_cast<std::uint32_t>(p[1]) << 16u) |
           (static_cast<std::uint32_t>(p[2]) << 8u) | p[3];
}
std::uint16_t be16(const std::uint8_t *p) { return static_cast<std::uint16_t>((p[0] << 8u) | p[1]); }

std::vector<std::uint8_t> utf_mask(std::size_t length) {
    std::vector<std::uint8_t> mask(length);
    std::uint32_t m = 0x655Fu;
    for (auto &b : mask) {
        b = static_cast<std::uint8_t>(m & 0xFFu);
        m *= 0x4115u;
    }
    return mask;
}

// One @UTF field of a row: its value and, for a per-row field, where its
// bytes are in the table.
struct UtfField {
    std::uint64_t value{};
    std::string text;
    std::size_t at = std::string::npos;  // npos: a constant of the column
    std::size_t width{};
};
using UtfRow = std::unordered_map<std::string, UtfField>;

// Parses a plain (unmasked) @UTF table.
bool parse_utf(const std::vector<std::uint8_t> &d, std::vector<UtfRow> &rows) {
    if (d.size() < 32u || std::memcmp(d.data(), "@UTF", 4) != 0) return false;
    const std::uint32_t rows_at = be32(d.data() + 8) + 8u, strings_at = be32(d.data() + 12) + 8u;
    const std::uint16_t columns = be16(d.data() + 24), row_length = be16(d.data() + 26);
    const std::uint32_t count = be32(d.data() + 28);
    const auto text_at = [&](std::uint32_t offset) {
        std::string s;
        for (std::size_t i = strings_at + offset; i < d.size() && d[i] != 0u; ++i) s.push_back(static_cast<char>(d[i]));
        return s;
    };
    const auto width_of = [](std::uint8_t type) -> std::size_t {
        switch (type) {
        case 0: case 1: return 1u;
        case 2: case 3: return 2u;
        case 4: case 5: case 8: case 0xA: return 4u;
        case 6: case 7: case 9: case 0xB: return 8u;
        default: return 0u;
        }
    };
    const auto read_field = [&](std::uint8_t type, std::size_t at, UtfField &field) -> bool {
        const std::size_t width = width_of(type);
        if (width == 0u || at + width > d.size()) return false;
        field.width = width;
        if (type == 0xA) {
            field.text = text_at(be32(d.data() + at));
            return true;
        }
        if (type == 0xB) return true;
        std::uint64_t v = 0u;
        for (std::size_t i = 0; i < width; ++i) v = (v << 8u) | d[at + i];
        field.value = v;
        return true;
    };
    struct Column {
        std::uint8_t flags{};
        std::string name;
        UtfField constant;
    };
    std::vector<Column> cols;
    std::size_t at = 32u;
    for (std::uint16_t c = 0; c < columns; ++c) {
        if (at + 5u > d.size()) return false;
        Column col{d[at], text_at(be32(d.data() + at + 1)), {}};
        at += 5u;
        if ((col.flags & 0xF0u) == 0x30u) {
            if (!read_field(col.flags & 0x0Fu, at, col.constant)) return false;
            at += col.constant.width;
        }
        cols.push_back(std::move(col));
    }
    for (std::uint32_t r = 0; r < count; ++r) {
        std::size_t pos = rows_at + static_cast<std::size_t>(r) * row_length;
        UtfRow row;
        for (const Column &col : cols) {
            if ((col.flags & 0xF0u) == 0x30u) {
                row[col.name] = col.constant;
            } else if ((col.flags & 0xF0u) == 0x50u) {
                UtfField field;
                if (!read_field(col.flags & 0x0Fu, pos, field)) return false;
                field.at = pos;
                pos += field.width;
                row[col.name] = std::move(field);
            }
        }
        rows.push_back(std::move(row));
    }
    return true;
}

// A chunk ("CPK ", "TOC "): its table as stored, unmasked, and whether it was masked.
struct UtfChunk {
    std::vector<std::uint8_t> stored;
    std::vector<std::uint8_t> plain;
    bool masked{};
    std::vector<UtfRow> rows;
};

bool read_chunk(const Reader &read, std::uint64_t offset, const char *magic, UtfChunk &chunk) {
    std::array<std::uint8_t, 16> head{};
    if (read(offset, head.data(), head.size()) != head.size() || std::memcmp(head.data(), magic, 4) != 0) return false;
    const std::uint64_t size = le32(head.data() + 8) | (static_cast<std::uint64_t>(le32(head.data() + 12)) << 32u);
    if (size < 32u || size > (64u << 20u)) return false;
    chunk.stored.resize(static_cast<std::size_t>(size));
    if (read(offset + 16u, chunk.stored.data(), chunk.stored.size()) != chunk.stored.size()) return false;
    chunk.plain = chunk.stored;
    if (std::memcmp(chunk.plain.data(), "@UTF", 4) != 0) {
        const auto mask = utf_mask(chunk.plain.size());
        for (std::size_t i = 0; i < chunk.plain.size(); ++i) chunk.plain[i] ^= mask[i];
        chunk.masked = true;
    }
    return parse_utf(chunk.plain, chunk.rows);
}

std::uint64_t field(const UtfRow &row, const char *name) {
    const auto found = row.find(name);
    return found == row.end() ? 0u : found->second.value;
}
std::string text_field(const UtfRow &row, const char *name) {
    const auto found = row.find(name);
    return found == row.end() ? std::string() : found->second.text;
}
std::string cpk_key(const UtfRow &row) {
    const std::string dir = text_field(row, "DirName");
    return upper(dir.empty() ? text_field(row, "FileName") : dir + "/" + text_field(row, "FileName"));
}
bool battle_voice(const UtfRow &row) { return upper(text_field(row, "FileName")).rfind(kBattleVoicePrefix, 0) == 0; }

// The 16 bytes a file starts with in the game's cipher: four words of its keystream w[i+1] = 3 w[i] + 1.
bool cipher_header(const std::uint8_t *p) {
    const std::uint32_t a = le32(p), b = le32(p + 4), c = le32(p + 8), d = le32(p + 12);
    return b == 3u * a + 1u && c == 3u * b + 1u && d == 3u * c + 1u;
}

// One CPK's file list.
struct Cpk {
    std::uint64_t toc{};
    std::uint64_t base{};  // where FileOffset counts from
    UtfChunk files;
};

std::optional<Cpk> read_cpk(const Reader &read, std::uint64_t file_size, std::string &why) {
    UtfChunk header;
    if (!read_chunk(read, 0u, "CPK ", header) || header.rows.empty()) {
        why = "no CPK header";
        return std::nullopt;
    }
    Cpk cpk;
    cpk.toc = field(header.rows[0], "TocOffset");
    const std::uint64_t content = field(header.rows[0], "ContentOffset");
    if (cpk.toc == 0u || cpk.toc >= file_size || !read_chunk(read, cpk.toc, "TOC ", cpk.files)) {
        why = "no file list (TOC)";
        return std::nullopt;
    }
    for (const UtfRow &row : cpk.files.rows)
        for (const char *name : {"FileOffset", "FileSize", "ExtractSize"})
            if (row.find(name) == row.end() || row.at(name).at == std::string::npos) {
                why = std::string("the file list has no per-file ") + name;
                return std::nullopt;
            }
    // Which base puts a file's own start (CRILAYLA, or the cipher's header) at its offset.
    bool found = false;
    for (std::size_t r = 0; r < cpk.files.rows.size() && !found; ++r) {
        const UtfRow &row = cpk.files.rows[r];
        if (field(row, "FileSize") < 16u) continue;
        for (const std::uint64_t base : {cpk.toc, content}) {
            std::array<std::uint8_t, 16> head{};
            if (read(base + field(row, "FileOffset"), head.data(), head.size()) != head.size()) continue;
            if (std::memcmp(head.data(), "CRILAYLA", 8) == 0 || cipher_header(head.data())) {
                cpk.base = base;
                found = true;
                break;
            }
        }
        if (r > 64u) break;
    }
    if (!found) {
        why = "can't tell where its file offsets count from";
        return std::nullopt;
    }
    return cpk;
}

// ODIN.CPK as the game reads it: this release's bytes, its file list sending
// the battle voice packs past its end, where the voice disc's copies are.
struct CpkMix {
    std::uint64_t own_size{};
    std::uint64_t size{};
    std::uint64_t table_at{};             // where the file list's table starts
    std::vector<std::uint8_t> table;      // the file list's table as the game reads it
    struct Part {
        std::uint64_t start{};   // in the file the game reads
        std::uint64_t length{};
        std::uint64_t source{};  // in the voice disc's ODIN.CPK
    };
    std::vector<Part> parts;
    std::size_t replaced{};
    std::size_t packs{};
    std::vector<std::string> kept;  // this release's packs the voice disc lacks
};

void put_be(std::vector<std::uint8_t> &table, const std::vector<std::uint8_t> *mask, const UtfField &at,
            std::uint64_t value) {
    for (std::size_t i = 0; i < at.width; ++i) {
        const std::size_t pos = at.at + i;
        auto byte = static_cast<std::uint8_t>(value >> (8u * (at.width - 1u - i)));
        table[pos] = mask != nullptr ? static_cast<std::uint8_t>(byte ^ (*mask)[pos]) : byte;
    }
}

struct OtherCpk {
    std::uint64_t start{};  // ODIN.CPK on the voice disc
    std::uint64_t size{};
    struct Pack {
        std::uint64_t offset{};  // in that ODIN.CPK
        std::uint64_t size{};
        std::uint64_t extract{};
    };
    std::unordered_map<std::string, Pack> packs;  // by DirName/FileName
};

std::shared_ptr<const CpkMix> build_cpk_mix(const Cpk &own, std::uint64_t own_size, const OtherCpk &other) {
    auto mix = std::make_shared<CpkMix>();
    mix->own_size = own_size;
    mix->table_at = own.toc + 16u;
    mix->table = own.files.stored;
    const std::vector<std::uint8_t> mask = own.files.masked ? utf_mask(mix->table.size()) : std::vector<std::uint8_t>{};
    std::uint64_t cursor = align(own_size);
    for (const UtfRow &row : own.files.rows) {
        if (!battle_voice(row)) continue;
        ++mix->packs;
        const auto found = other.packs.find(cpk_key(row));
        if (found == other.packs.end()) {
            mix->kept.push_back(text_field(row, "FileName"));
            continue;
        }
        const OtherCpk::Pack &pack = found->second;
        if (cursor < own.base) continue;
        const std::uint64_t offset = cursor - own.base;
        // The fields are only as wide as the table made them.
        const auto fits = [](const UtfField &f, std::uint64_t v) { return f.width >= 8u || v < (std::uint64_t{1} << (8u * f.width)); };
        if (!fits(row.at("FileOffset"), offset) || !fits(row.at("FileSize"), pack.size) ||
            !fits(row.at("ExtractSize"), pack.extract)) {
            mix->kept.push_back(text_field(row, "FileName"));
            continue;
        }
        const std::vector<std::uint8_t> *m = own.files.masked ? &mask : nullptr;
        put_be(mix->table, m, row.at("FileOffset"), offset);
        put_be(mix->table, m, row.at("FileSize"), pack.size);
        put_be(mix->table, m, row.at("ExtractSize"), pack.extract);
        mix->parts.push_back({cursor, pack.size, pack.offset});
        ++mix->replaced;
        cursor = align(cursor + pack.size);
    }
    mix->size = mix->parts.empty() ? own_size : cursor;
    return mix;
}

class CpkFile final : public hle_extension::FileFilter {
public:
    CpkFile(std::shared_ptr<const CpkMix> mix, hle_extension::DiscFileReader own, std::shared_ptr<OtherDisc> disc,
            std::uint64_t other_start, std::uint64_t other_size)
        : mix_(std::move(mix)), own_(std::move(own)), disc_(std::move(disc)), other_start_(other_start),
          other_size_(other_size) {}

    [[nodiscard]] std::uint64_t size() const override { return mix_->size; }

    std::size_t read(std::uint64_t offset, std::uint8_t *destination, std::size_t length) override {
        if (offset >= mix_->size) return 0u;
        length = static_cast<std::size_t>(std::min<std::uint64_t>(length, mix_->size - offset));
        const std::uint64_t end = offset + length;
        // This release's bytes, then zeros past its end.
        std::size_t got = 0u;
        if (offset < mix_->own_size) {
            const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(length, mix_->own_size - offset));
            got = own_(offset, destination, want);
        }
        if (got < length) std::memset(destination + got, 0, length - got);
        // The file list as changed.
        const std::uint64_t table_end = mix_->table_at + mix_->table.size();
        if (offset < table_end && end > mix_->table_at) {
            const std::uint64_t from = std::max(offset, mix_->table_at), to = std::min(end, table_end);
            std::memcpy(destination + (from - offset), mix_->table.data() + (from - mix_->table_at),
                        static_cast<std::size_t>(to - from));
        }
        // The voice disc's packs.
        if (end > mix_->own_size) {
            auto part = std::upper_bound(mix_->parts.begin(), mix_->parts.end(), offset,
                                         [](std::uint64_t at, const CpkMix::Part &p) { return at < p.start; });
            if (part != mix_->parts.begin()) --part;
            for (; part != mix_->parts.end() && part->start < end; ++part) {
                const std::uint64_t from = std::max(offset, part->start), to = std::min(end, part->start + part->length);
                if (from >= to) continue;
                disc_->read_at(other_start_, other_size_, part->source + (from - part->start),
                               destination + (from - offset), static_cast<std::size_t>(to - from));
            }
        }
        return length;
    }

private:
    std::shared_ptr<const CpkMix> mix_;
    hle_extension::DiscFileReader own_;
    std::shared_ptr<OtherDisc> disc_;
    std::uint64_t other_start_{};
    std::uint64_t other_size_{};
};

struct VoiceState {
    std::shared_ptr<OtherDisc> other;
    std::optional<OtherCpk> other_cpk;           // the voice disc's battle voice packs
    std::shared_ptr<const CpkMix> cpk_mix;       // built at the first open
    std::uint64_t cpk_for_size{};
    bool cpk_given_up{};
    std::optional<Archive> other_archive;
    std::shared_ptr<const Layout> layout;  // built at the first open
    std::uint64_t layout_for_size{};       // this release's archive size it was built for
    bool given_up{};
    bool announced{};
    std::unordered_map<std::string, std::shared_ptr<const MovieMix>> movies;  // by path, with own size
    std::unordered_map<std::string, bool> movie_refused;
};

VoiceState &voice() {
    static VoiceState state;
    return state;
}

std::filesystem::path path_from_setting(const std::string &value) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(value.data()), value.size()));
}

// A movie: this release's picture with the other disc's sound, when it has a
// movie of the same name with sound in the same format.
std::shared_ptr<hle_extension::FileFilter> open_movie(const std::string &path, std::uint64_t size,
                                                      hle_extension::DiscFileReader own) {
    VoiceState &state = voice();
    const std::string key = upper(path) + "|" + std::to_string(size);
    if (state.movie_refused.count(key) != 0u) return nullptr;
    const auto entry = state.other->image->find(path);
    if (!entry || entry->directory) return nullptr;
    const std::uint64_t donor_start = static_cast<std::uint64_t>(entry->lba) * IsoImage::kSectorSize;
    const std::uint64_t donor_size = entry->size;
    const std::string name = std::filesystem::path(path).filename().string();
    auto found = state.movies.find(key);
    if (found == state.movies.end()) {
        const SoundTrack mine = scan_movie(own, size);
        OtherDisc *disc = state.other.get();
        const Reader donor_reader = [disc, donor_start, donor_size](std::uint64_t offset, std::uint8_t *destination,
                                                                    std::size_t length) {
            return disc->read_at(donor_start, donor_size, offset, destination, length);
        };
        const SoundTrack theirs = scan_movie(donor_reader, donor_size);
        std::string why;
        if (!mine.ok) why = "this release's movie isn't laid out as expected";
        else if (!theirs.ok) why = "the voice disc's movie isn't laid out as expected";
        else if (mine.frame != theirs.frame) why = "the voice disc's movie sound is in another format";
        if (!why.empty()) {
            std::cerr << "[vc2-voice] " << name << ": " << why << ": keeping this release's sound\n";
            state.movie_refused[key] = true;
            return nullptr;
        }
        auto mix = std::make_shared<MovieMix>();
        mix->size = size;
        mix->pts_shift = *mine.first_pts - *theirs.first_pts;
        mix->slots = mine.packs.size();
        mix->donor.assign(static_cast<std::size_t>((size + kPack - 1u) / kPack), -1);
        const std::size_t count = std::min(mine.packs.size(), theirs.packs.size());
        for (std::size_t i = 0; i < count; ++i)
            mix->donor[static_cast<std::size_t>(mine.packs[i] / kPack)] = static_cast<std::int64_t>(theirs.packs[i]);
        mix->replaced = count;
        std::cerr << "[vc2-voice] " << name << ": the voice disc's sound (" << count << " of " << mix->slots
                  << " sound packets";
        if (theirs.packs.size() > mine.packs.size())
            std::cerr << "; its last " << theirs.packs.size() - mine.packs.size() << " don't fit";
        std::cerr << ")\n";
        found = state.movies.emplace(key, std::move(mix)).first;
    }
    return std::make_shared<MovieFile>(found->second, std::move(own), state.other, donor_start, donor_size);
}

// ODIN.CPK with the voice disc's battle voice packs.
std::shared_ptr<hle_extension::FileFilter> open_cpk(std::uint64_t size, hle_extension::DiscFileReader own) {
    VoiceState &state = voice();
    if (state.cpk_given_up || !state.other_cpk) return nullptr;
    if (!state.cpk_mix || state.cpk_for_size != size) {
        std::string why;
        const auto mine = read_cpk(own, size, why);
        if (!mine) {
            std::cerr << "[vc2-voice] this release's ODIN.CPK can't be read (" << why << "): battle voices stay its own\n";
            state.cpk_given_up = true;
            return nullptr;
        }
        auto mix = build_cpk_mix(*mine, size, *state.other_cpk);
        if (mix->replaced == 0u) {
            std::cerr << "[vc2-voice] the voice disc has none of this release's " << mix->packs
                      << " battle voice packs: battle voices stay its own\n";
            state.cpk_given_up = true;
            return nullptr;
        }
        std::cerr << "[vc2-voice] battle voices from the voice disc: " << mix->replaced << " of " << mix->packs
                  << " packs (ODIN.CPK " << kBattleVoicePrefix << "*.MVP)";
        if (!mix->kept.empty()) {
            std::cerr << "; kept:";
            for (std::size_t i = 0; i < mix->kept.size() && i < 20u; ++i) std::cerr << " " << mix->kept[i];
        }
        std::cerr << "\n";
        state.cpk_mix = std::move(mix);
        state.cpk_for_size = size;
    }
    return std::make_shared<CpkFile>(state.cpk_mix, std::move(own), state.other, state.other_cpk->start,
                                     state.other_cpk->size);
}

std::shared_ptr<hle_extension::FileFilter> open_replacement(const std::string &path, std::uint64_t size,
                                                            hle_extension::DiscFileReader own) {
    const std::string name = upper(path);
    if (name.rfind(kMovieFolder, 0) == 0 && name.size() > 4u && name.compare(name.size() - 4u, 4u, ".PMF") == 0)
        return open_movie(path, size, std::move(own));
    if (name == kCpkArchive) return open_cpk(size, std::move(own));
    if (name != kVoiceArchive) return nullptr;
    VoiceState &state = voice();
    if (state.given_up) return nullptr;
    if (!state.layout || state.layout_for_size != size) {
        std::string why;
        const auto own_archive = read_archive(own, size, why);
        if (!own_archive) {
            std::cerr << "[vc2-voice] this release's voice archive can't be read (" << why
                      << "): keeping its own voices\n";
            state.given_up = true;
            return nullptr;
        }
        state.layout = build_layout(*own_archive, *state.other_archive);
        state.layout_for_size = size;
        if (state.layout->replaced == 0u) {
            std::cerr << "[vc2-voice] the voice disc has none of this release's lines: keeping its own voices\n";
            state.given_up = true;
            state.layout.reset();
            return nullptr;
        }
    }
    if (!state.announced) {
        state.announced = true;
        std::cerr << "[vc2-voice] voices from " << state.other->path.filename().string() << ": "
                  << state.layout->replaced << " of " << state.layout->total << " lines";
        if (state.layout->replaced < state.layout->total) {
            std::cerr << " (the other " << state.layout->total - state.layout->replaced << " keep this release's voice:";
            for (std::size_t i = 0; i < state.layout->kept.size() && i < 20u; ++i) std::cerr << " " << state.layout->kept[i];
            if (state.layout->kept.size() > 20u) std::cerr << " ...";
            std::cerr << ")";
        }
        std::cerr << "\n";
    }
    return std::make_shared<VoiceArchive>(state.layout, std::move(own), state.other);
}

}  // namespace

void install_voice() {
    if (options::get(options::Key::VoiceReplace) != "on") return;
    const std::string &setting = options::get(options::Key::VoiceDisc);
    if (setting.empty()) {
        std::cerr << "[vc2-voice] Replace language audio is on, but no voice disc image is chosen\n";
        return;
    }
    VoiceState &state = voice();
    auto other = std::make_shared<OtherDisc>();
    other->path = path_from_setting(setting);
    try {
        other->image = std::make_unique<IsoImage>(other->path);
    } catch (const std::exception &e) {
        std::cerr << "[vc2-voice] can't open the voice disc image: " << e.what() << "\n";
        return;
    }
    const auto entry = other->image->find(kVoiceArchive);
    if (!entry || entry->directory) {
        std::cerr << "[vc2-voice] " << other->path.filename().string()
                  << " has no voice archive (STREAM/OD_VOICE.AFS): is it a Valkyria Chronicles II disc image?\n";
        return;
    }
    other->start = static_cast<std::uint64_t>(entry->lba) * IsoImage::kSectorSize;
    other->size = entry->size;
    std::string why;
    const Reader reader = [disc = other.get()](std::uint64_t offset, std::uint8_t *destination, std::size_t length) {
        return disc->read(offset, destination, length);
    };
    auto archive = read_archive(reader, other->size, why);
    if (!archive) {
        std::cerr << "[vc2-voice] the voice disc's archive can't be read (" << why << ")\n";
        return;
    }
    // "Keep disc images in memory": the voice disc's voices and movies too
    // (only those are read from it), copied in the background like the game's
    // own disc image (patch 0038).
    if (settings::current().disc_in_memory) {
        const std::string name = other->path.filename().string();
        (void)other->image->preload(other->start, other->size, name + " voices");
        for (const std::string &file : other->image->list(kMovieFolder)) {
            const auto movie = other->image->find(std::string(kMovieFolder) + file);
            if (movie && !movie->directory)
                (void)other->image->preload(static_cast<std::uint64_t>(movie->lba) * IsoImage::kSectorSize,
                                            movie->size, name + " " + file);
        }
    }
    // The battle voices: the voice disc's ODIN.CPK and its packs.
    if (const auto cpk = other->image->find(kCpkArchive); cpk && !cpk->directory) {
        OtherCpk packs;
        packs.start = static_cast<std::uint64_t>(cpk->lba) * IsoImage::kSectorSize;
        packs.size = cpk->size;
        OtherDisc *disc = other.get();
        const Reader cpk_reader = [disc, start = packs.start, size = packs.size](std::uint64_t offset,
                                                                               std::uint8_t *destination,
                                                                               std::size_t length) {
            return disc->read_at(start, size, offset, destination, length);
        };
        std::string cpk_why;
        if (const auto theirs = read_cpk(cpk_reader, packs.size, cpk_why)) {
            for (const UtfRow &row : theirs->files.rows)
                if (battle_voice(row))
                    packs.packs.emplace(cpk_key(row), OtherCpk::Pack{theirs->base + field(row, "FileOffset"),
                                                                     field(row, "FileSize"), field(row, "ExtractSize")});
            std::cerr << "[vc2-voice] voice disc battle voices: " << packs.packs.size() << " packs\n";
            if (!packs.packs.empty()) state.other_cpk = std::move(packs);
        } else {
            std::cerr << "[vc2-voice] the voice disc's ODIN.CPK can't be read (" << cpk_why << "): battle voices stay this release's\n";
        }
    }
    state.other = std::move(other);
    state.other_archive = std::move(archive);
    hle_extension::set_disc_file_source(open_replacement);
    std::cerr << "[vc2-voice] voice disc " << state.other->path.filename().string() << ": "
              << state.other_archive->entries.size() << " recordings\n";
}

}  // namespace portablekit::vc2
