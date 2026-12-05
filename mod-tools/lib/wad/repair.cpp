#include <error.hpp>
#include <hash/xxh64.hpp>
#include <io/file.hpp>
#include <log.hpp>
#include <wad/repair.hpp>

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <regex>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

using namespace lol;
using namespace lol::wad;

namespace {
    enum : std::uint8_t {
        T_STRING = 0x10,
        T_HASH = 0x11,
        T_FILE = 0x12,
        T_LIST = 0x80,
        T_LIST2 = 0x81,
        T_POINTER = 0x82,
        T_EMBED = 0x83,
        T_LINK = 0x84,
        T_OPTION = 0x85,
        T_MAP = 0x86,
        T_FLAG = 0x87,
    };

    constexpr auto raw_size(std::uint8_t type) noexcept -> std::size_t {
        switch (type) {
            case 1:
            case 2:
            case 3:
            case T_FLAG:
                return 1;
            case 4:
            case 5:
                return 2;
            case 6:
            case 7:
            case 10:
            case 15:
                return 4;
            case 8:
            case 9:
            case 11:
                return 8;
            case 12:
                return 12;
            case 13:
                return 16;
            case 14:
                return 64;
            default:
                return 0;
        }
    }

    struct Field;

    struct Node {
        std::uint8_t type = 0;
        std::string raw;            // fixed-size payloads and string bytes
        std::uint64_t num = 0;      // hash, link, file
        std::uint8_t elem = 0;      // list/option element type, map value type
        std::uint8_t key = 0;       // map key type
        std::uint32_t cls = 0;      // pointer/embed class; 0 is a null pointer
        std::vector<Node> items;    // list items, option value, map keys and values interleaved
        std::vector<Field> fields;  // pointer/embed fields
        std::uint8_t width = 4;     // hash: 4 bytes, or 8 in newer files (which don't say which)
    };

    struct Field {
        std::uint32_t name = 0;
        Node value;
    };

    struct Object {
        std::uint32_t cls = 0;
        std::uint32_t path = 0;
        std::vector<Field> fields;
    };

    struct PropFile {
        std::uint32_t version = 0;
        std::vector<std::string> links;
        std::vector<Object> objects;
        std::string tail;
    };

    struct ParseError : std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    // Newer files store some Hash values in 8 bytes instead of 4 without saying which. Like
    // LeagueToolkit's ltk_meta, the width is the one that makes every sized region end where it says:
    // a list's items share the width its size gives, a map's keys and values the one combination
    // that fits, and the hashes of a struct are tried 4 bytes first, 8 second, backtracking.
    struct Reader {
        char const* cur;
        char const* end;
        std::size_t budget = 1u << 16;  // backtracking steps for one file

        auto need(std::size_t count) -> void {
            if ((std::size_t)(end - cur) < count) throw ParseError("truncated .bin");
        }

        template <typename T>
        auto num() -> T {
            need(sizeof(T));
            T value;
            std::memcpy(&value, cur, sizeof(T));
            cur += sizeof(T);
            return value;
        }

        auto bytes(std::size_t count) -> std::string {
            need(count);
            auto result = std::string(cur, count);
            cur += count;
            return result;
        }

        // The region of a sized value: [cur, cur + size) of the reader's range.
        auto region(std::uint32_t size) -> char const* {
            need(size);
            return cur + size;
        }

        auto expect_end(char const* region_end) -> void {
            if (cur != region_end) throw ParseError("value size mismatch");
        }

        // A struct's fields, which must end exactly at region_end.
        auto fields(char const* region_end) -> std::vector<Field> {
            auto const count = num<std::uint16_t>();
            auto result = std::vector<Field>{};
            result.reserve(count);
            if (!fields_from(result, count, region_end)) throw ParseError("struct size mismatch");
            return result;
        }

        auto fields_from(std::vector<Field>& out, std::size_t left, char const* region_end) -> bool {
            if (!left) return cur == region_end;
            auto const start = cur;
            auto const name = num<std::uint32_t>();
            auto const type = num<std::uint8_t>();
            auto const after_type = cur;
            auto const ambiguous = type == T_HASH || (type == T_OPTION && cur != end && (std::uint8_t)*cur == T_HASH);
            for (std::uint8_t width : {4, 8}) {
                if (width == 8 && !ambiguous) break;
                if (!budget--) throw ParseError("hash width search too long");
                cur = after_type;
                try {
                    out.push_back(Field{.name = name, .value = value(type, width)});
                } catch (ParseError const&) {
                    continue;
                }
                if (fields_from(out, left - 1, region_end)) return true;
                out.pop_back();
            }
            cur = start;
            return false;
        }

        auto value(std::uint8_t type, std::uint8_t width = 4) -> Node {
            auto node = Node{.type = type};
            switch (type) {
                case T_STRING:
                    node.raw = bytes(num<std::uint16_t>());
                    break;
                case T_HASH:
                    node.width = width;
                    node.num = width == 8 ? num<std::uint64_t>() : num<std::uint32_t>();
                    break;
                case T_LINK:
                    node.num = num<std::uint32_t>();
                    break;
                case T_FILE:
                    node.num = num<std::uint64_t>();
                    break;
                case T_LIST:
                case T_LIST2: {
                    node.elem = num<std::uint8_t>();
                    auto const region_end = region(num<std::uint32_t>());
                    auto const count = num<std::uint32_t>();
                    auto item_width = std::uint8_t{4};
                    if (node.elem == T_HASH && count) {
                        auto const body = (std::size_t)(region_end - cur);
                        if (body != 4u * count && body != 8u * count) throw ParseError("hash list size mismatch");
                        item_width = body == 8u * count ? 8 : 4;
                    }
                    node.items.resize(count);
                    for (auto& item : node.items) item = value(node.elem, item_width);
                    expect_end(region_end);
                    break;
                }
                case T_POINTER:
                case T_EMBED:
                    if ((node.cls = num<std::uint32_t>())) {
                        auto const region_end = region(num<std::uint32_t>());
                        node.fields = fields(region_end);
                    }
                    break;
                case T_OPTION:
                    node.elem = num<std::uint8_t>();
                    if (num<std::uint8_t>()) node.items.push_back(value(node.elem, width));
                    break;
                case T_MAP: {
                    node.key = num<std::uint8_t>();
                    node.elem = num<std::uint8_t>();
                    auto const region_end = region(num<std::uint32_t>());
                    auto const count = num<std::uint32_t>();
                    auto const body = cur;
                    auto read = [&](std::uint8_t key_width, std::uint8_t value_width) -> std::optional<std::vector<Node>> {
                        cur = body;
                        auto items = std::vector<Node>{};
                        try {
                            for (std::uint32_t i = 0; i != count; ++i) {
                                items.push_back(value(node.key, key_width));
                                items.push_back(value(node.elem, value_width));
                            }
                        } catch (ParseError const&) {
                            return std::nullopt;
                        }
                        if (cur != region_end) return std::nullopt;
                        return items;
                    };
                    auto items = read(4, 4);
                    if (!items && (node.key == T_HASH || node.elem == T_HASH)) {
                        // The one other combination that fits; none or two of them is no answer
                        auto found = std::optional<std::vector<Node>>{};
                        auto end_at = cur;
                        for (auto [k, v] : {std::pair<std::uint8_t, std::uint8_t>{4, 8}, {8, 4}, {8, 8}}) {
                            if ((k == 8 && node.key != T_HASH) || (v == 8 && node.elem != T_HASH)) continue;
                            if (!budget--) throw ParseError("hash width search too long");
                            if (auto other = read(k, v)) {
                                if (found) throw ParseError("ambiguous hash widths in a map");
                                found = std::move(other);
                                end_at = cur;
                            }
                        }
                        items = std::move(found);
                        cur = end_at;
                    }
                    if (!items) throw ParseError("map size mismatch");
                    node.items = std::move(*items);
                    cur = region_end;
                    break;
                }
                default:
                    if (auto const size = raw_size(type)) {
                        node.raw = bytes(size);
                    } else {
                        throw ParseError(fmt::format("unknown .bin value type {:#x}", type));
                    }
            }
            return node;
        }
    };

    struct Writer {
        std::string out;

        template <typename T>
        auto num(T value) -> void {
            out.append((char const*)&value, sizeof(T));
        }

        auto size_slot() -> std::size_t {
            num<std::uint32_t>(0);
            return out.size() - sizeof(std::uint32_t);
        }

        auto fill_size(std::size_t slot) -> void {
            auto const size = (std::uint32_t)(out.size() - slot - sizeof(std::uint32_t));
            std::memcpy(out.data() + slot, &size, sizeof(size));
        }

        auto fields(std::vector<Field> const& fields) -> void {
            num((std::uint16_t)fields.size());
            for (auto const& field : fields) {
                num(field.name);
                num(field.value.type);
                value(field.value);
            }
        }

        auto value(Node const& node) -> void {
            switch (node.type) {
                case T_STRING:
                    num((std::uint16_t)node.raw.size());
                    out += node.raw;
                    break;
                case T_HASH:
                    if (node.width == 8) {
                        num((std::uint64_t)node.num);
                    } else {
                        num((std::uint32_t)node.num);
                    }
                    break;
                case T_LINK:
                    num((std::uint32_t)node.num);
                    break;
                case T_FILE:
                    num((std::uint64_t)node.num);
                    break;
                case T_LIST:
                case T_LIST2: {
                    num(node.elem);
                    auto const slot = size_slot();
                    num((std::uint32_t)node.items.size());
                    for (auto const& item : node.items) value(item);
                    fill_size(slot);
                    break;
                }
                case T_POINTER:
                case T_EMBED:
                    num(node.cls);
                    if (node.cls) {
                        auto const slot = size_slot();
                        fields(node.fields);
                        fill_size(slot);
                    }
                    break;
                case T_OPTION:
                    num(node.elem);
                    num((std::uint8_t)node.items.size());
                    for (auto const& item : node.items) value(item);
                    break;
                case T_MAP: {
                    num(node.key);
                    num(node.elem);
                    auto const slot = size_slot();
                    num((std::uint32_t)(node.items.size() / 2));
                    for (auto const& item : node.items) value(item);
                    fill_size(slot);
                    break;
                }
                default:
                    out += node.raw;
            }
        }
    };

    auto parse(std::string_view data) -> PropFile {
        auto reader = Reader{data.data(), data.data() + data.size()};
        if (reader.bytes(4) != "PROP") throw ParseError("not a PROP file");
        auto file = PropFile{.version = reader.num<std::uint32_t>()};
        if (file.version >= 2) {
            file.links.resize(reader.num<std::uint32_t>());
            for (auto& link : file.links) link = reader.bytes(reader.num<std::uint16_t>());
        }
        auto classes = std::vector<std::uint32_t>(reader.num<std::uint32_t>());
        for (auto& cls : classes) cls = reader.num<std::uint32_t>();
        for (auto const cls : classes) {
            auto const size = reader.num<std::uint32_t>();
            reader.need(size);
            auto sub = Reader{reader.cur, reader.cur + size};
            auto object = Object{.cls = cls, .path = sub.num<std::uint32_t>()};
            object.fields = sub.fields(sub.end);
            reader.cur = sub.end;
            file.objects.push_back(std::move(object));
        }
        file.tail.assign(reader.cur, reader.end);
        return file;
    }

    auto serialize(PropFile const& file) -> std::string {
        auto writer = Writer{};
        writer.out += "PROP";
        writer.num(file.version);
        if (file.version >= 2) {
            writer.num((std::uint32_t)file.links.size());
            for (auto const& link : file.links) {
                writer.num((std::uint16_t)link.size());
                writer.out += link;
            }
        }
        writer.num((std::uint32_t)file.objects.size());
        for (auto const& object : file.objects) writer.num(object.cls);
        for (auto const& object : file.objects) {
            auto const slot = writer.size_slot();
            writer.num(object.path);
            writer.fields(object.fields);
            writer.fill_size(slot);
        }
        writer.out += file.tail;
        return std::move(writer.out);
    }

    // Decompressed contents of an entry, if it is a PROP file (patch files, PTCH, are left alone).
    auto prop_bytes(EntryData const& data) -> std::optional<std::string> {
        try {
            if (data.extension() != ".bin") return std::nullopt;
            auto const bytes = data.into_decompressed().bytes();
            auto view = std::string_view(bytes.data(), bytes.size());
            if (!view.starts_with("PROP")) return std::nullopt;
            return std::string(view);
        } catch (std::exception const&) {
            error::stack().clear();
            return std::nullopt;
        }
    }

    template <typename Fields, typename Visit>
    auto walk(Fields& fields, std::uint32_t owner, Visit& visit) -> void;

    template <typename N, typename Visit>
    auto walk_node(N& node, Visit& visit) -> void {
        if ((node.type == T_POINTER || node.type == T_EMBED) && node.cls) {
            walk(node.fields, node.cls, visit);
        }
        for (auto& item : node.items) walk_node(item, visit);
    }

    template <typename Fields, typename Visit>
    auto walk(Fields& fields, std::uint32_t owner, Visit& visit) -> void {
        for (auto& field : fields) {
            visit(owner, field);
            walk_node(field.value, visit);
        }
    }

    enum : std::uint8_t { AS_NONE = 0, AS_TEXT = 1, AS_FILE_HASH = 2 };

    // How a field stores asset paths: as text or as 64-bit file hashes, directly or in a list/option.
    auto path_storage(Node const& node) -> std::uint8_t {
        auto type = node.type;
        if (type == T_LIST || type == T_LIST2 || type == T_OPTION) type = node.elem;
        return type == T_STRING ? AS_TEXT : type == T_FILE ? AS_FILE_HASH : AS_NONE;
    }

    auto to_file_hashes(Node& node) -> void {
        if (node.type == T_STRING) {
            node.type = T_FILE;
            node.num = hash::Xxh64(node.raw);
            node.raw.clear();
            return;
        }
        node.elem = T_FILE;
        for (auto& item : node.items) to_file_hashes(item);
    }

    constexpr auto owner_key(std::uint32_t owner, std::uint32_t field) noexcept -> std::uint64_t {
        return ((std::uint64_t)owner << 32) | field;
    }

    // What the installed game's own .bin files look like, learned from one WAD.
    struct Layout {
        std::unordered_map<std::uint64_t, std::uint8_t> storage_by_owner;
        std::unordered_map<std::uint32_t, std::uint8_t> storage_by_name;
        // Classes whose every object carries a hash field set to the object's own path hash.
        std::unordered_map<std::uint32_t, std::uint32_t> self_id_field;

        static auto learn(Archive const& stock) -> Layout {
            auto layout = Layout{};
            auto objects_of_class = std::unordered_map<std::uint32_t, std::size_t>{};
            auto self_ids = std::unordered_map<std::uint64_t, std::size_t>{};
            auto record = [&layout](std::uint32_t owner, Field const& field) {
                if (auto const storage = path_storage(field.value)) {
                    layout.storage_by_owner[owner_key(owner, field.name)] |= storage;
                    layout.storage_by_name[field.name] |= storage;
                }
            };
            for (auto const& [name, data] : stock.entries) {
                auto const bytes = prop_bytes(data);
                if (!bytes) continue;
                auto file = PropFile{};
                try {
                    file = parse(*bytes);
                } catch (ParseError const&) {
                    continue;
                }
                for (auto& object : file.objects) {
                    ++objects_of_class[object.cls];
                    for (auto const& field : object.fields) {
                        if (field.value.type == T_HASH && field.value.num == object.path) {
                            ++self_ids[owner_key(object.cls, field.name)];
                        }
                    }
                    walk(object.fields, object.cls, record);
                }
            }
            for (auto const& [key, count] : self_ids) {
                auto const cls = (std::uint32_t)(key >> 32);
                if (count == objects_of_class[cls]) layout.self_id_field.emplace(cls, (std::uint32_t)key);
            }
            return layout;
        }

        auto wants_file_hash(std::uint32_t owner, std::uint32_t field) const -> bool {
            if (auto i = storage_by_owner.find(owner_key(owner, field)); i != storage_by_owner.end()) {
                if (i->second == AS_FILE_HASH) return true;
            }
            auto i = storage_by_name.find(field);
            return i != storage_by_name.end() && i->second == AS_FILE_HASH;
        }
    };

    // Shared .bin files were renamed from DATA/<Champ>_Skins_... to
    // DATA/Characters/<Champ>/<Champ>_Multi_Skins_...
    auto renamed_shared_bin(std::string const& path) -> std::optional<std::string> {
        static auto const pattern = std::regex(R"(^DATA/([^/]+?)_Skins_(.+)$)", std::regex::icase);
        auto match = std::smatch{};
        if (!std::regex_match(path, match, pattern)) return std::nullopt;
        auto const champ = match[1].str();
        return "DATA/Characters/" + champ + "/" + champ + "_Multi_Skins_" + match[2].str();
    }

    template <typename Exists>
    auto repair(PropFile& file, Layout const& layout, Exists const& exists) -> std::size_t {
        auto changes = std::size_t{};

        for (auto& link : file.links) {
            if (exists(link)) continue;
            if (auto renamed = renamed_shared_bin(link); renamed && exists(*renamed)) {
                link = std::move(*renamed);
                ++changes;
            }
        }

        for (auto& object : file.objects) {
            auto const self_id = layout.self_id_field.find(object.cls);
            if (self_id == layout.self_id_field.end()) continue;
            auto const has_self_id = std::any_of(object.fields.begin(), object.fields.end(), [&](Field const& field) {
                return field.name == self_id->second;
            });
            if (!has_self_id) {
                object.fields.push_back(Field{.name = self_id->second, .value = Node{.type = T_HASH, .num = object.path}});
                ++changes;
            }
        }

        auto convert = [&layout, &changes](std::uint32_t owner, Field& field) {
            if (path_storage(field.value) == AS_TEXT && layout.wants_file_hash(owner, field.name)) {
                to_file_hashes(field.value);
                ++changes;
            }
        };
        for (auto& object : file.objects) walk(object.fields, object.cls, convert);

        return changes;
    }
}

auto wad::repair_outdated_bins(Index& mod, Index const& game) -> std::size_t {
    lol_trace_func(lol_trace_var("{}", mod.name));
    auto layouts = std::unordered_map<std::string, Layout>{};
    auto known_paths = std::unordered_set<std::uint64_t>{};
    auto exists = [&known_paths](std::string const& path) {
        return known_paths.contains(hash::Xxh64(path));
    };
    auto repaired = std::size_t{};

    for (auto& [mount_name, mounted] : mod.mounts) {
        auto const base = game.find_by_mount_name_or_overlap(mount_name, mounted.archive);
        if (!base) continue;

        for (auto& [name, data] : mounted.archive.entries) {
            auto const bytes = prop_bytes(data);
            if (!bytes) continue;

            auto file = PropFile{};
            try {
                file = parse(*bytes);
            } catch (ParseError const& e) {
                logw("Skipping unreadable .bin {:#016x} in {}: {}", (std::uint64_t)name, mod.name, e.what());
                continue;
            }
            if (serialize(file) != *bytes) {
                logw("Skipping .bin {:#016x} in {}: unsupported layout", (std::uint64_t)name, mod.name);
                continue;
            }

            if (known_paths.empty()) {
                for (auto const* index : {&game, (Index const*)&mod}) {
                    for (auto const& [other_name, other] : index->mounts) {
                        for (auto const& [path, entry] : other.archive.entries) known_paths.insert(path);
                    }
                }
            }
            auto layout = layouts.find(base->name());
            if (layout == layouts.end()) {
                layout = layouts.emplace(base->name(), Layout::learn(base->archive)).first;
            }

            if (repair(file, layout->second, exists)) {
                auto const out = serialize(file);
                data = EntryData::from_raw(io::Bytes::from_vector(std::vector<char>(out.begin(), out.end())), 0);
                ++repaired;
            }
        }
    }
    return repaired;
}

// ---------------------------------------------------------------------------------------------------
// Skins packaged to play as the base skin (fix_rebased_skins)

namespace {
    // The lower-case FNV-1a hash a .bin stores class and field names as.
    constexpr auto fnv1a(std::string_view name) noexcept -> std::uint32_t {
        auto value = std::uint32_t{0x811C9DC5};
        for (char c : name) {
            value ^= (std::uint8_t)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
            value *= 0x01000193u;
        }
        return value;
    }

    constexpr std::uint32_t CLS_SKIN_DATA = fnv1a("SkinCharacterDataProperties");
    constexpr std::uint32_t F_OBJECT_PATH = fnv1a("objectPath");
    constexpr std::uint32_t F_SKIN_NAME = fnv1a("championSkinName");
    constexpr std::uint32_t F_AUDIO = fnv1a("skinAudioProperties");
    constexpr std::uint32_t F_TAGS = fnv1a("tagEventList");
    constexpr std::uint32_t F_BANK_UNITS = fnv1a("bankUnits");
    constexpr std::uint32_t F_BANK_PATH = fnv1a("bankPath");
    constexpr std::uint32_t F_EVENTS = fnv1a("events");
    constexpr std::uint32_t F_KEYWORDS_REQUIRED = fnv1a("keywordsRequired");
    constexpr std::uint32_t F_KEYWORDS_EXCLUDED = fnv1a("keywordsExcluded");
    // As the game's own files store them (CommunityDragon's hashes.binfields/bintypes agree)
    static_assert(CLS_SKIN_DATA == 0x9b67e9f6 && F_SKIN_NAME == 0x2d78c328 && F_OBJECT_PATH == 0x1d369c29);
    static_assert(F_KEYWORDS_REQUIRED == 0x14435bb0 && F_KEYWORDS_EXCLUDED == 0xc178fac7 && F_TAGS == 0xd65bac4d);

    auto lower(std::string str) -> std::string {
        for (auto& c : str) c = (char)std::tolower((unsigned char)c);
        return str;
    }

    auto same_text(std::string_view a, std::string_view b) -> bool {
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
                   return std::tolower((unsigned char)x) == std::tolower((unsigned char)y);
               });
    }

    auto find_field(std::vector<Field> const& fields, std::uint32_t name) -> Node const* {
        for (auto const& field : fields) {
            if (field.name == name) return &field.value;
        }
        return nullptr;
    }

    auto string_of(std::vector<Field> const& fields, std::uint32_t name) -> std::string {
        auto const node = find_field(fields, name);
        return node && node->type == T_STRING ? node->raw : std::string{};
    }

    auto strings_of(Node const* node) -> std::vector<std::string> {
        auto result = std::vector<std::string>{};
        if (!node || (node->type != T_LIST && node->type != T_LIST2) || node->elem != T_STRING) return result;
        for (auto const& item : node->items) result.push_back(item.raw);
        return result;
    }

    // The sound setup of a skin: its tags, and per bank unit the banks it loads and the events it lists.
    struct SkinAudio {
        std::vector<std::string> tags;
        std::vector<std::string> bank_paths;  // every unit's, in load order
        std::vector<std::string> events;
    };

    auto audio_of(Object const& skin) -> SkinAudio {
        auto result = SkinAudio{};
        auto const audio = find_field(skin.fields, F_AUDIO);
        if (!audio || audio->type != T_EMBED) return result;
        result.tags = strings_of(find_field(audio->fields, F_TAGS));
        auto const units = find_field(audio->fields, F_BANK_UNITS);
        if (!units) return result;
        for (auto const& unit : units->items) {
            if (unit.type != T_EMBED && unit.type != T_POINTER) continue;
            for (auto& path : strings_of(find_field(unit.fields, F_BANK_PATH))) result.bank_paths.push_back(path);
            for (auto& event : strings_of(find_field(unit.fields, F_EVENTS))) result.events.push_back(event);
        }
        return result;
    }

    // A .bin loaded for the fix: from the mod when it ships it, otherwise the game's.
    struct LoadedBin {
        std::string mount;
        hash::Xxh64 path;
        Mounted const* game_mount = nullptr;  // where the game keeps it; null when the mod ships it
        PropFile file;
        bool changed = false;
    };

    struct BinSet {
        Index& mod;
        Index const& game;
        std::deque<LoadedBin> bins;  // deque: pointers into it stay valid

        // The bin at *path*: the mod's own copy if it has one, else the game's. Null when unreadable.
        auto load(hash::Xxh64 path) -> LoadedBin* {
            for (auto& bin : bins) {
                if (bin.path == path) return &bin;
            }
            for (auto const* index : {(Index const*)&mod, &game}) {
                for (auto const& [mount_name, mounted] : index->mounts) {
                    auto const entry = mounted.archive.entries.find(path);
                    if (entry == mounted.archive.entries.end()) continue;
                    auto const bytes = prop_bytes(entry->second);
                    if (!bytes) return nullptr;
                    auto bin = LoadedBin{.mount = mount_name, .path = path};
                    try {
                        bin.file = parse(*bytes);
                    } catch (ParseError const&) {
                        return nullptr;
                    }
                    // Only a file this code can write back byte for byte is ever changed
                    if (serialize(bin.file) != *bytes) return nullptr;
                    bin.game_mount = index == &game ? &mounted : nullptr;
                    bins.push_back(std::move(bin));
                    return &bins.back();
                }
            }
            return nullptr;
        }

        // Writes every changed bin into the mod, the game's ones as new entries of the same WAD.
        auto store() -> std::size_t {
            auto stored = std::size_t{};
            for (auto& bin : bins) {
                if (!bin.changed) continue;
                auto const out = serialize(bin.file);
                auto data = EntryData::from_raw(io::Bytes::from_vector(std::vector<char>(out.begin(), out.end())), 0);
                auto target = mod.mounts.find(bin.mount);
                if (target == mod.mounts.end()) {
                    target = mod.mounts
                                 .emplace(bin.mount,
                                          Mounted{fs::path("WAD") / bin.game_mount->relpath.filename(), Archive{}})
                                 .first;
                }
                target->second.archive.entries.insert_or_assign(bin.path, std::move(data));
                ++stored;
            }
            return stored;
        }
    };

    constexpr std::uint32_t F_RESOLVER = fnv1a("mResourceResolver");
    constexpr std::uint32_t F_RESOURCE_MAP = fnv1a("resourceMap");
    constexpr std::uint32_t CLS_VFX_SYSTEM = fnv1a("VfxSystemDefinitionData");
    constexpr std::uint32_t F_PARTICLE_NAME = fnv1a("particleName");
    constexpr std::uint32_t F_PARTICLE_PATH = fnv1a("particlePath");
    constexpr std::uint32_t F_COMPLEX_EMITTERS = fnv1a("complexEmitterDefinitionData");
    constexpr std::uint32_t F_SIMPLE_EMITTERS = fnv1a("simpleEmitterDefinitionData");
    constexpr std::uint32_t F_EMITTER_NAME = fnv1a("emitterName");
    constexpr std::uint32_t F_LIFETIME = fnv1a("lifetime");
    static_assert(F_RESOLVER == 0x62286e7e && F_RESOURCE_MAP == 0xd2f58721 && CLS_VFX_SYSTEM == 0x45cd899f);

    // A skin's effect map (ResourceResolver.resourceMap): effect key -> the effect it plays, by path
    // hash. Null when the skin has none or it isn't loaded.
    template <typename Find>
    auto effect_map(Object const& skin, Find const& find) -> Node const* {
        auto const link = find_field(skin.fields, F_RESOLVER);
        if (!link || link->type != T_LINK) return nullptr;
        auto const* resolver = find((std::uint32_t)link->num);
        if (!resolver) return nullptr;
        auto const map = find_field(resolver->fields, F_RESOURCE_MAP);
        return map && map->type == T_MAP ? map : nullptr;
    }

    auto effect_entries(Node const* map) -> std::map<std::uint32_t, std::uint32_t> {
        auto out = std::map<std::uint32_t, std::uint32_t>{};
        if (!map) return out;
        for (std::size_t i = 0; i + 1 < map->items.size(); i += 2) {
            out[(std::uint32_t)map->items[i].num] = (std::uint32_t)map->items[i + 1].num;
        }
        return out;
    }

    // What identifies an effect apart from the skin it's made for: the words of its name without the
    // champion and skin ones (Nasus_Skin05_E_Tar_Warning: e, tar, warning), its emitters' names, and
    // whether every emitter stops by itself (has a lifetime).
    struct EffectShape {
        std::vector<std::string> words;
        std::vector<std::string> emitters;
        bool timed = true;
    };

    auto effect_shape(Object const& system, std::string const& champion) -> EffectShape {
        auto shape = EffectShape{};
        auto const name = lower(string_of(system.fields, F_PARTICLE_NAME));
        auto const skin_word = std::regex("skin[0-9]+");
        auto word = std::string{};
        auto flush = [&] {
            if (!word.empty() && word != lower(champion) && word != "base" && !std::regex_match(word, skin_word)) {
                shape.words.push_back(word);
            }
            word.clear();
        };
        for (char c : name) {
            if (c == '_') flush();
            else word += c;
        }
        flush();
        for (auto const field : {F_COMPLEX_EMITTERS, F_SIMPLE_EMITTERS}) {
            auto const list = find_field(system.fields, field);
            if (!list) continue;
            for (auto const& emitter : list->items) {
                shape.emitters.push_back(lower(string_of(emitter.fields, F_EMITTER_NAME)));
                if (!find_field(emitter.fields, F_LIFETIME)) shape.timed = false;
            }
        }
        return shape;
    }

    // The effects the server plays only for the skin itself. The server picks which effect keys to play
    // by the skin number it knows the player by; for a skin packaged as the base skin that's the base
    // skin's, so effect keys only the skin's own effect map holds (Infernal Nasus's Nasus_E_Tar_Warning,
    // played instead of the base skin's Nasus_E_Warning) are never played. A key, or an effect, the skin's
    // own data names outside its effect map (child effects, persistent effects, missiles) is one the
    // client plays itself, and is left alone.
    //
    // A base key is paired with a key only the skin has when the skin left the base key as the base skin
    // maps it (it isn't the effect the skin shows), the skin-only effect is the same effect made for the
    // skin (its name's words hold all of the base effect's, or its emitters are the same and the names
    // share a word past the ability's), and the pairing is one to one. Effects without a lifetime of their own are never paired with timed ones, which
    // would never end. Returns base key -> the skin-only effect to play for it.
    template <typename Find>
    auto skin_only_effects(std::map<std::uint32_t, std::uint32_t> const& real,
                           std::map<std::uint32_t, std::uint32_t> const& base,
                           Find const& find,
                           std::vector<Object const*> const& loaded_objects,
                           std::string const& champion) -> std::map<std::uint32_t, std::uint32_t> {
        auto named = std::unordered_set<std::uint32_t>{};
        for (auto const* object : loaded_objects) {
            auto visit = [&](std::uint32_t, Field const& field) {
                // An effect's own names for itself aren't a use of it
                if (field.name == F_RESOURCE_MAP || field.name == F_OBJECT_PATH || field.name == F_PARTICLE_NAME ||
                    field.name == F_PARTICLE_PATH) {
                    return;
                }
                auto each = [&](auto& self, Node const& node) -> void {
                    if (node.type == T_HASH || node.type == T_LINK) named.insert((std::uint32_t)node.num);
                    if (node.type == T_STRING) named.insert(fnv1a(node.raw));
                    if (node.type != T_POINTER && node.type != T_EMBED) {
                        for (auto const& item : node.items) self(self, item);
                    }
                };
                each(each, field.value);
            };
            walk(object->fields, object->cls, visit);
        }
        auto shapes = std::unordered_map<std::uint32_t, std::optional<EffectShape>>{};
        auto shape_of = [&](std::uint32_t path) -> EffectShape const* {
            auto [it, inserted] = shapes.try_emplace(path);
            if (inserted) {
                auto const* object = find(path);
                if (object && object->cls == CLS_VFX_SYSTEM) it->second = effect_shape(*object, champion);
            }
            return it->second ? &*it->second : nullptr;
        };
        auto contains = [](std::vector<std::string> const& outer, std::vector<std::string> const& inner) {
            return std::all_of(inner.begin(), inner.end(), [&](auto const& w) {
                return std::find(outer.begin(), outer.end(), w) != outer.end();
            });
        };
        auto candidates = std::map<std::uint32_t, std::vector<std::uint32_t>>{};  // base key -> skin keys
        auto claimed = std::map<std::uint32_t, std::size_t>{};                   // skin key -> base keys
        for (auto const& [key, path] : base) {
            auto const kept = real.find(key);
            if (kept == real.end() || kept->second != path) continue;  // the skin shows its own effect
            auto const* from = shape_of(path);
            if (!from || from->words.size() < 2) continue;  // an ability letter alone says too little
            for (auto const& [skin_key, skin_path] : real) {
                if (base.contains(skin_key) || named.contains(skin_key) || named.contains(skin_path)) continue;
                auto const* to = shape_of(skin_path);
                if (!to || to->words.empty() || to->words.front() != from->words.front()) continue;
                if (from->timed && !to->timed) continue;
                auto const shared = std::any_of(from->words.begin() + 1, from->words.end(), [&](auto const& w) {
                    return std::find(to->words.begin() + 1, to->words.end(), w) != to->words.end();
                });
                auto const same_emitters = !from->emitters.empty() && from->emitters == to->emitters && shared;
                if (!same_emitters && !contains(to->words, from->words)) continue;
                // A child effect is spawned by its parent effect, not by the server
                auto const child = [](std::vector<std::string> const& words) {
                    return std::any_of(words.begin(), words.end(), [](auto const& w) { return w.starts_with("child"); });
                };
                if (child(to->words) && !child(from->words)) continue;
                candidates[key].push_back(skin_key);
                ++claimed[skin_key];
            }
        }
        auto out = std::map<std::uint32_t, std::uint32_t>{};
        for (auto const& [key, skin_keys] : candidates) {
            if (skin_keys.size() != 1 || claimed[skin_keys.front()] != 1) continue;
            out[key] = real.at(skin_keys.front());
        }
        return out;
    }

    // Effect filters written for the skin's own name, matched to the name the package gives it: every
    // emitter is drawn for the package's name exactly when the game draws it for the skin's, and for the
    // skin's own name and the champion's other skins (*others*) exactly as before. These files are loaded
    // for every player of the champion, so one who owns the real skin keeps seeing it as the game draws it.
    //
    // Whether a keywordsRequired list of several names wants any of them or all of them is not known, so
    // a required list is never given a second name: an effect only the skin draws gets its requirement
    // removed and every other skin of the champion excluded instead. Excluded lists want none of their
    // names (the game's own lists exclude several skins at once). Every change is checked under both
    // readings of keywordsRequired, and undone unless both agree with the game's.
    auto match_effect_filters(PropFile& file, std::string const& real, std::string const& package,
                              std::vector<std::string> const& others) -> std::size_t {
        auto changes = std::size_t{};
        auto names = [](Node const* list, std::string const& name) {
            return list && std::any_of(list->items.begin(), list->items.end(), [&](Node const& item) {
                       return same_text(item.raw, name);
                   });
        };
        auto lists = [](std::vector<Field>& fields) {
            auto result = std::pair<Node*, Node*>{};
            for (auto& field : fields) {
                auto& list = field.value;
                if ((list.type != T_LIST && list.type != T_LIST2) || list.elem != T_STRING) continue;
                if (field.name == F_KEYWORDS_REQUIRED) result.first = &list;
                if (field.name == F_KEYWORDS_EXCLUDED) result.second = &list;
            }
            return result;
        };
        // Drawn for *name*, reading a required list as any of its names or as all of them
        auto drawn = [&](std::vector<Field>& fields, std::string const& name, bool all) {
            auto const [required, excluded] = lists(fields);
            auto const required_ok =
                !required || required->items.empty() ||
                (all ? std::all_of(required->items.begin(), required->items.end(),
                                   [&](Node const& item) { return same_text(item.raw, name); })
                     : names(required, name));
            return required_ok && !names(excluded, name);
        };
        auto filter = [&](std::vector<Field>& fields) {
            auto const [required, excluded] = lists(fields);
            if (!required && !excluded) return;
            if (drawn(fields, package, false) == drawn(fields, real, false) &&
                drawn(fields, package, true) == drawn(fields, real, true)) {
                return;
            }
            auto const wanted = drawn(fields, real, false);
            auto const before = fields;
            auto add_excluded = [&](std::string const& name) {
                auto [req, exc] = lists(fields);
                if (names(exc, name)) return;
                if (!exc) {
                    auto list = Node{.type = req ? req->type : (std::uint8_t)T_LIST, .elem = T_STRING};
                    fields.push_back(Field{.name = F_KEYWORDS_EXCLUDED, .value = std::move(list)});
                    exc = lists(fields).second;
                }
                exc->items.push_back(Node{.type = T_STRING, .raw = name});
            };
            if (wanted) {
                // The skin's own effect: drawn for the package's name too
                if (names(excluded, package)) {
                    std::erase_if(excluded->items, [&](Node const& item) { return same_text(item.raw, package); });
                }
                auto const only_real = required && !required->items.empty() &&
                                       std::all_of(required->items.begin(), required->items.end(),
                                                   [&](Node const& item) { return same_text(item.raw, real); });
                if (only_real) {
                    std::erase_if(fields, [](Field const& field) { return field.name == F_KEYWORDS_REQUIRED; });
                    for (auto const& other : others) {
                        if (!same_text(other, real) && !same_text(other, package)) add_excluded(other);
                    }
                }
            } else if (excluded) {
                // An effect hidden for the skin (the base effects it replaces): hidden for the package too
                add_excluded(package);
            } else if (names(required, package)) {
                // An effect drawn only for the base skin, whose name the package took: required of a name
                // no skin has instead (an emptied list would draw it for everyone)
                for (auto& item : required->items) {
                    if (same_text(item.raw, package)) item.raw = "zushi:hidden:" + package;
                }
            }
            auto original = before;
            auto agrees = true;
            for (auto const all : {false, true}) {
                agrees = agrees && drawn(fields, package, all) == drawn(original, real, all) &&
                         drawn(fields, real, all) == drawn(original, real, all);
                for (auto const& other : others) {
                    if (same_text(other, real) || same_text(other, package)) continue;
                    agrees = agrees && drawn(fields, other, all) == drawn(original, other, all);
                }
            }
            if (agrees) {
                ++changes;
            } else {
                fields = before;
            }
        };
        auto visit = [&](auto& self, Node& node) -> void {
            if ((node.type == T_POINTER || node.type == T_EMBED) && node.cls) {
                filter(node.fields);
                for (auto& field : node.fields) self(self, field.value);
            }
            for (auto& item : node.items) self(self, item);
        };
        for (auto& object : file.objects) {
            filter(object.fields);
            for (auto& field : object.fields) visit(visit, field.value);
        }
        return changes;
    }

    // Wwise's 32-bit FNV-1 of the lower-cased name: an event's id.
    auto wwise_id(std::string_view name) -> std::uint32_t {
        auto value = std::uint32_t{0x811C9DC5};
        for (unsigned char c : name) {
            value *= 0x01000193u;
            value ^= (unsigned char)std::tolower(c);
        }
        return value;
    }

    // A sound bank, kept as its chunks; only the HIRC objects are split out.
    struct Bank {
        struct Object {
            std::uint8_t type = 0;
            std::uint32_t id = 0;
            std::string body;
        };
        std::uint32_t version = 0;
        std::vector<std::pair<std::string, std::string>> chunks;  // tag, body; HIRC's body is rebuilt
        std::vector<Object> objects;
        bool changed = false;

        static auto parse(std::string_view data) -> std::optional<Bank> {
            auto bank = Bank{};
            auto has_hirc = false;
            auto pos = std::size_t{};
            while (pos != data.size()) {
                if (data.size() - pos < 8) return std::nullopt;
                auto size = std::uint32_t{};
                std::memcpy(&size, data.data() + pos + 4, 4);
                if (data.size() - pos - 8 < size) return std::nullopt;
                auto const tag = std::string(data.substr(pos, 4));
                auto const body = data.substr(pos + 8, size);
                if (tag == "BKHD" && size >= 4) std::memcpy(&bank.version, body.data(), 4);
                if (tag == "HIRC") {
                    if (has_hirc || size < 4) return std::nullopt;
                    has_hirc = true;
                    auto count = std::uint32_t{};
                    std::memcpy(&count, body.data(), 4);
                    auto at = std::size_t{4};
                    for (std::uint32_t i = 0; i != count; ++i) {
                        if (body.size() - at < 9) return std::nullopt;
                        auto object = Object{.type = (std::uint8_t)body[at]};
                        auto object_size = std::uint32_t{};
                        std::memcpy(&object_size, body.data() + at + 1, 4);
                        if (object_size < 4 || body.size() - at - 5 < object_size) return std::nullopt;
                        std::memcpy(&object.id, body.data() + at + 5, 4);
                        object.body = std::string(body.substr(at + 9, object_size - 4));
                        bank.objects.push_back(std::move(object));
                        at += 5 + object_size;
                    }
                    if (at != body.size()) return std::nullopt;
                }
                bank.chunks.emplace_back(tag, tag == "HIRC" ? std::string{} : std::string(body));
                pos += 8 + size;
            }
            if (!has_hirc || !bank.version) return std::nullopt;
            return bank;
        }

        auto serialize() const -> std::string {
            auto out = std::string{};
            auto put = [&out](std::uint32_t value) { out.append((char const*)&value, 4); };
            for (auto const& [tag, body] : chunks) {
                out += tag;
                if (tag != "HIRC") {
                    put((std::uint32_t)body.size());
                    out += body;
                    continue;
                }
                auto const slot = out.size();
                put(0);
                put((std::uint32_t)objects.size());
                for (auto const& object : objects) {
                    out += (char)object.type;
                    put((std::uint32_t)object.body.size() + 4);
                    put(object.id);
                    out += object.body;
                }
                auto const size = (std::uint32_t)(out.size() - slot - 4);
                std::memcpy(out.data() + slot, &size, 4);
            }
            return out;
        }

        // An event's actions. Banks after version 122 count them with Wwise's variable-length integer.
        auto actions(Object const& event) const -> std::optional<std::vector<std::uint32_t>> {
            auto const& body = event.body;
            auto count = std::uint64_t{};
            auto at = std::size_t{};
            if (version <= 122) {
                if (body.size() < 4) return std::nullopt;
                count = (std::uint8_t)body[0] | (std::uint8_t)body[1] << 8 | (std::uint8_t)body[2] << 16 |
                        (std::uint64_t)(std::uint8_t)body[3] << 24;
                at = 4;
            } else {
                for (;; ++at) {
                    if (at == body.size() || at == 5) return std::nullopt;
                    count = count << 7 | ((std::uint8_t)body[at] & 0x7F);
                    if (!((std::uint8_t)body[at] & 0x80)) break;
                }
                ++at;
            }
            if (body.size() != at + count * 4) return std::nullopt;
            auto result = std::vector<std::uint32_t>(count);
            std::memcpy(result.data(), body.data() + at, count * 4);
            return result;
        }

        auto set_actions(Object& event, std::vector<std::uint32_t> const& list) const -> void {
            auto body = std::string{};
            if (version <= 122) {
                auto const count = (std::uint32_t)list.size();
                body.append((char const*)&count, 4);
            } else {
                auto groups = std::string{};
                auto value = list.size();
                groups += (char)(value & 0x7F);
                while (value >>= 7) groups += (char)((value & 0x7F) | 0x80);
                body.append(groups.rbegin(), groups.rend());
            }
            body.append((char const*)list.data(), list.size() * 4);
            event.body = std::move(body);
        }
    };

    // The banks a skin loads, in its load order, and which event and actions each request finds.
    struct LoadedBanks {
        struct Source {
            std::string path;
            EntryData* mod_entry = nullptr;  // the mod's own file: the only kind ever changed
            Bank bank;
            bool from_mod = false;            // the mod ships the file (whether or not it can be rewritten)
            std::string game_mount;           // for the game's files: the WAD holding it
            bool exact = false;               // the bank writes back byte for byte
        };
        std::vector<Source> banks;
        std::unordered_map<std::uint32_t, std::pair<std::size_t, std::size_t>> events;  // id -> bank, object
        std::unordered_map<std::uint32_t, std::size_t> actions;                        // id -> first bank

        static auto load(std::vector<std::string> const& paths, Index& mod, Index const& game, bool from_mod)
            -> LoadedBanks {
            auto result = LoadedBanks{};
            for (auto const& path : paths) {
                auto const name = hash::Xxh64(path);
                auto const* data = (EntryData const*)nullptr;
                auto* mod_entry = (EntryData*)nullptr;
                auto game_mount = std::string{};
                if (from_mod) {
                    for (auto& [_, mounted] : mod.mounts) {
                        if (auto i = mounted.archive.entries.find(name); i != mounted.archive.entries.end()) {
                            data = mod_entry = &i->second;
                            break;
                        }
                    }
                }
                auto const from_mod_file = data != nullptr;
                if (!data) {
                    for (auto const& [mount_name, mounted] : game.mounts) {
                        if (auto i = mounted.archive.entries.find(name); i != mounted.archive.entries.end()) {
                            data = &i->second;
                            game_mount = mount_name;
                            break;
                        }
                    }
                }
                if (!data) continue;
                auto bank = std::optional<Bank>{};
                auto exact = false;
                try {
                    auto const bytes = data->into_decompressed().bytes();
                    auto const view = std::string_view(bytes.data(), bytes.size());
                    if (!view.starts_with("BKHD")) continue;
                    bank = Bank::parse(view);
                    // Only a bank this code can write back byte for byte is ever changed
                    exact = bank && bank->serialize() == view;
                    if (!exact) mod_entry = nullptr;
                } catch (std::exception const&) {
                    error::stack().clear();
                    continue;
                }
                if (!bank) continue;
                auto const index = result.banks.size();
                for (std::size_t i = 0; i != bank->objects.size(); ++i) {
                    auto const& object = bank->objects[i];
                    if (object.type == 4) result.events.try_emplace(object.id, index, i);
                    if (object.type == 3) result.actions.try_emplace(object.id, index);
                }
                result.banks.push_back(Source{.path = path,
                                              .mod_entry = mod_entry,
                                              .bank = std::move(*bank),
                                              .from_mod = from_mod_file,
                                              .game_mount = game_mount,
                                              .exact = exact});
            }
            return result;
        }

        auto actions_of(std::uint32_t event) const -> std::optional<std::vector<std::uint32_t>> {
            auto const i = events.find(event);
            if (i == events.end()) return std::nullopt;
            auto const& bank = banks[i->second.first].bank;
            return bank.actions(bank.objects[i->second.second]);
        }
    };

    // Play_sfx_<tag>_<rest>: the event's kind (Play_sfx), tag and rest; nullopt for other names.
    struct EventName {
        std::string kind;
        std::string tag;
        std::string rest;
    };

    auto split_event(std::string const& name) -> std::optional<EventName> {
        auto const first = name.find('_');
        auto const second = first == std::string::npos ? first : name.find('_', first + 1);
        auto const third = second == std::string::npos ? second : name.find('_', second + 1);
        if (third == std::string::npos || third == second + 1 || third + 1 == name.size()) return std::nullopt;
        return EventName{name.substr(0, second), name.substr(second + 1, third - second - 1), name.substr(third + 1)};
    }

    // Events a package's own banks define that one of the game's banks the skin loads before them
    // defines too, differently (a package made for the base skin lists the game's base banks and then its
    // own, which name the skin's sounds by the base tag). Two loaded banks defining one id leave Wwise
    // keeping only one, the first loaded, so the package's sound or voice line was lost to the base
    // skin's. The game's bank gets a copy in the mod without those events, leaving the package's
    // definitions the only ones whichever one Wwise would keep. Returns the events removed.
    auto unshadow_package_events(Object const& package_skin, Index& mod, Index const& game, std::string const& mod_name)
        -> std::size_t {
        auto const audio = audio_of(package_skin);
        auto banks = LoadedBanks::load(audio.bank_paths, mod, game, true);
        // id -> (bank, object) of every definition, in load order
        auto definitions = std::unordered_map<std::uint32_t, std::vector<std::pair<std::size_t, std::size_t>>>{};
        for (std::size_t b = 0; b != banks.banks.size(); ++b) {
            auto const& objects = banks.banks[b].bank.objects;
            for (std::size_t o = 0; o != objects.size(); ++o) {
                if (objects[o].type == 4) definitions[objects[o].id].emplace_back(b, o);
            }
        }
        auto drop = std::map<std::size_t, std::unordered_set<std::uint32_t>>{};
        for (auto const& [id, where] : definitions) {
            if (where.size() < 2) continue;
            auto const [first_bank, first_object] = where.front();
            auto const& first = banks.banks[first_bank];
            if (first.from_mod || !first.exact || first.game_mount.empty()) continue;
            auto const& body = first.bank.objects[first_object].body;
            auto const overridden = std::any_of(where.begin() + 1, where.end(), [&](auto const& at) {
                auto const& source = banks.banks[at.first];
                return source.from_mod && source.bank.objects[at.second].body != body;
            });
            if (overridden) drop[first_bank].insert(id);
        }
        auto removed = std::size_t{};
        for (auto const& [index, ids] : drop) {
            auto& source = banks.banks[index];
            auto bank = source.bank;
            std::erase_if(bank.objects, [&](auto const& object) { return object.type == 4 && ids.contains(object.id); });
            auto const out = bank.serialize();
            auto const check = Bank::parse(out);
            lol_throw_if_msg(!check || check->objects.size() != bank.objects.size(),
                             "Rewritten sound bank {} doesn't read back",
                             source.path);
            auto const* game_wad = &game.mounts.at(source.game_mount);
            auto target = mod.mounts.find(source.game_mount);
            if (target == mod.mounts.end()) {
                target = mod.mounts
                             .emplace(source.game_mount, Mounted{fs::path("WAD") / game_wad->relpath.filename(), Archive{}})
                             .first;
            }
            target->second.archive.entries.insert_or_assign(
                hash::Xxh64(source.path),
                EntryData::from_raw(io::Bytes::from_vector(std::vector<char>(out.begin(), out.end())), 0));
            removed += ids.size();
        }
        if (removed) logi("Left {} sound event(s) of {} to the package's own banks", removed, mod_name);
        return removed;
    }

    // Gives back the base layer of the requests the game's skin answers with two layers (base tag and
    // skin tag) when the package answers them with the skin's layer only. Returns the events changed.
    auto restore_sound_layers(Object const& package_skin, Object const& game_skin, Index& mod, Index const& game,
                              std::string const& mod_name) -> std::size_t {
        auto const package = audio_of(package_skin);
        auto const real = audio_of(game_skin);
        auto const tagged = [](std::vector<std::string> const& tags, std::string const& tag) {
            return std::any_of(tags.begin(), tags.end(), [&](auto const& t) { return same_text(t, tag); });
        };
        auto base_tags = std::vector<std::string>{};
        auto skin_tags = std::vector<std::string>{};
        for (auto const& tag : real.tags) (tagged(package.tags, tag) ? base_tags : skin_tags).push_back(tag);
        if (base_tags.empty() || skin_tags.empty()) return 0;

        auto listed = std::unordered_set<std::string>{};
        for (auto const& event : real.events) listed.insert(lower(event));
        auto const real_banks = LoadedBanks::load(real.bank_paths, mod, game, false);
        auto package_banks = LoadedBanks::load(package.bank_paths, mod, game, true);

        // What the package must add to one event so it plays what the game's skin plays under the base
        // tag. Empty when nothing is missing; nullopt when it can't be done safely.
        struct Edit {
            std::size_t bank;
            std::size_t object;
            std::vector<std::uint32_t> actions;
        };
        auto edit_for = [&](std::string const& base_name) -> std::optional<std::vector<Edit>> {
            auto const id = wwise_id(base_name);
            auto const wanted = real_banks.actions_of(id);
            if (!wanted) return std::vector<Edit>{};  // the game's skin doesn't answer it under the base tag
            auto const found = package_banks.events.find(id);
            if (found == package_banks.events.end()) return std::nullopt;
            auto const [bank_index, object_index] = found->second;
            auto& source = package_banks.banks[bank_index];
            auto actions = source.bank.actions(source.bank.objects[object_index]);
            if (!actions || !source.mod_entry) return std::nullopt;
            auto changed = false;
            for (auto const action : *wanted) {
                if (std::find(actions->begin(), actions->end(), action) != actions->end()) continue;
                // An action only plays when one of the skin's banks holds it, and what it plays too. Wwise
                // looks actions and their targets up by id when the event is posted, by which time all the
                // skin's banks are loaded, whichever order they load in.
                auto const loaded = package_banks.actions.find(action);
                if (loaded == package_banks.actions.end()) return std::nullopt;
                auto const& action_bank = package_banks.banks[loaded->second].bank;
                auto const object = std::find_if(action_bank.objects.begin(), action_bank.objects.end(),
                                                 [&](auto const& o) { return o.type == 3 && o.id == action; });
                if (object == action_bank.objects.end() || object->body.size() < 6) return std::nullopt;
                auto type = std::uint16_t{};
                auto target = std::uint32_t{};
                std::memcpy(&type, object->body.data(), 2);
                std::memcpy(&target, object->body.data() + 2, 4);
                constexpr auto ACTION_PLAY = std::uint16_t{0x0403};  // others (Stop...) may aim at global buses
                auto const target_loaded = type != ACTION_PLAY || std::any_of(package_banks.banks.begin(), package_banks.banks.end(), [&](auto const& s) {
                    return std::any_of(s.bank.objects.begin(), s.bank.objects.end(), [&](auto const& o) { return o.id == target; });
                });
                if (!target_loaded) return std::nullopt;
                actions->push_back(action);
                changed = true;
            }
            if (!changed) return std::vector<Edit>{};
            return std::vector<Edit>{Edit{bank_index, object_index, std::move(*actions)}};
        };

        // The requests to look at: every event either skin lists, under any of the game skin's tags,
        // asked under each base tag. Bank units' event lists go stale (an event the skin's bank holds may
        // be missing from them), so they only name candidates; the banks decide.
        auto requests = std::vector<EventName>{};
        {
            auto seen = std::unordered_set<std::string>{};
            for (auto const* names : {&real.events, &package.events}) {
                for (auto const& name : *names) {
                    auto const parts = split_event(name);
                    if (!parts || !tagged(real.tags, parts->tag)) continue;
                    // Voice lines are one voice or the other: the game's skin loads the base voice and its
                    // own with the same line names, so they are never layered
                    if (!same_text(parts->kind, "Play_sfx") && !same_text(parts->kind, "Stop_sfx")) continue;
                    for (auto const& base_tag : base_tags) {
                        auto request = EventName{parts->kind, base_tag, parts->rest};
                        if (seen.insert(lower(request.kind + "_" + request.tag + "_" + request.rest)).second) {
                            requests.push_back(std::move(request));
                        }
                    }
                }
            }
        }

        auto restored = std::size_t{};
        auto done = std::unordered_set<std::string>{};
        for (auto const& request : requests) {
            auto const* parts = &request;
            // Two layers: the game's skin answers the request under the base tag and under a skin tag
            auto const two_layers = std::any_of(skin_tags.begin(), skin_tags.end(), [&](auto const& skin_tag) {
                auto const name = parts->kind + "_" + skin_tag + "_" + parts->rest;
                return listed.contains(lower(name)) || real_banks.actions_of(wwise_id(name)).has_value();
            });
            if (!two_layers) continue;
            auto const group = lower(parts->kind.substr(parts->kind.find('_')) + "_" + parts->tag + "_" + parts->rest);
            if (!done.insert(group).second) continue;
            // A layer that plays has to stop too: its Play and its Stop are restored together or not at all
            auto const media = parts->kind.substr(parts->kind.find('_') + 1);
            auto edits = std::vector<Edit>{};
            auto possible = true;
            for (auto const* verb : {"Play", "Stop"}) {
                auto const edit = edit_for(std::string(verb) + "_" + media + "_" + parts->tag + "_" + parts->rest);
                if (!edit) {
                    possible = false;
                    break;
                }
                edits.insert(edits.end(), edit->begin(), edit->end());
            }
            if (!possible || edits.empty()) continue;
            for (auto& edit : edits) {
                auto& source = package_banks.banks[edit.bank];
                source.bank.set_actions(source.bank.objects[edit.object], edit.actions);
                source.bank.changed = true;
                ++restored;
            }
        }

        for (auto& source : package_banks.banks) {
            if (!source.bank.changed) continue;
            auto const out = source.bank.serialize();
            auto const check = Bank::parse(out);
            lol_throw_if_msg(!check || check->objects.size() != source.bank.objects.size(),
                             "Rewritten sound bank {} doesn't read back",
                             source.path);
            *source.mod_entry = EntryData::from_raw(io::Bytes::from_vector(std::vector<char>(out.begin(), out.end())), 0);
        }
        if (restored) logi("Restored the base sound layer of {} event(s) in {}", restored, mod_name);
        return restored;
    }
}

auto wad::fix_rebased_skins(Index& mod, Index const& game) -> std::size_t {
    lol_trace_func(lol_trace_var("{}", mod.name));
    // The mod's skin data that names another skin as its own: a skin packaged as the base skin
    struct Rebased {
        hash::Xxh64 bin;
        std::size_t object;
        std::uint32_t source;
    };
    auto rebased = std::vector<Rebased>{};
    for (auto const& [mount_name, mounted] : mod.mounts) {
        for (auto const& [name, data] : mounted.archive.entries) {
            auto const bytes = prop_bytes(data);
            if (!bytes) continue;
            auto file = PropFile{};
            try {
                file = parse(*bytes);
            } catch (ParseError const&) {
                continue;
            }
            for (std::size_t i = 0; i != file.objects.size(); ++i) {
                auto const& object = file.objects[i];
                if (object.cls != CLS_SKIN_DATA) continue;
                auto const self = find_field(object.fields, F_OBJECT_PATH);
                if (self && self->type == T_HASH && self->num != object.path) {
                    rebased.push_back(Rebased{name, i, (std::uint32_t)self->num});
                    continue;
                }
                // No objectPath of another skin (Radiant Serpent Sett ships none, and repair_outdated_bins
                // then adds its own): the skin it comes from is the one whose game .bin it links,
                // DATA/Characters/<champion>/Skins/Skin<n>.bin, when that's another skin
                auto const champion = lower(mount_name.substr(0, mount_name.find('.')));
                auto const skin_bin = std::regex("data/characters/([^/]+)/skins/skin([0-9]+)\\.bin");
                auto sources = std::vector<std::uint32_t>{};
                for (auto const& link : file.links) {
                    auto match = std::smatch{};
                    auto const path = lower(link);
                    if (!std::regex_match(path, match, skin_bin) || match[1].str() != champion) continue;
                    auto const source = fnv1a(fmt::format("characters/{}/skins/skin{}", champion, std::stoi(match[2].str())));
                    if (source != object.path && std::find(sources.begin(), sources.end(), source) == sources.end()) {
                        sources.push_back(source);
                    }
                }
                if (sources.size() == 1) rebased.push_back(Rebased{name, i, sources.front()});
            }
        }
    }
    if (rebased.empty()) return 0;

    auto bins = BinSet{mod, game, {}};
    auto changed_banks = std::size_t{};
    for (auto const& skin : rebased) {
        auto* package_bin = bins.load(skin.bin);
        if (!package_bin) continue;
        // Everything the package's skin data loads: its own bin and, through links, the game's
        auto loaded = std::vector<LoadedBin*>{bins.load(skin.bin)};
        for (std::size_t i = 0; i != loaded.size(); ++i) {
            for (auto const& link : loaded[i]->file.links) {
                auto* bin = bins.load(hash::Xxh64(link));
                if (bin && std::find(loaded.begin(), loaded.end(), bin) == loaded.end()) loaded.push_back(bin);
            }
        }
        auto const* game_skin = (Object const*)nullptr;
        auto find_skin = [&](LoadedBin const* bin) {
            if (!bin || !bin->game_mount) return;
            for (auto const& object : bin->file.objects) {
                if (object.cls == CLS_SKIN_DATA && object.path == skin.source) game_skin = &object;
            }
        };
        for (auto const* bin : loaded) find_skin(bin);
        if (!game_skin) {
            // A package that doesn't link the skin's own bin: the game keeps it at
            // DATA/Characters/<champion>/Skins/Skin<n>.bin, read here for reference only (the package
            // doesn't load it, so it's never changed)
            auto champion = package_bin->mount.substr(0, package_bin->mount.find('.'));
            for (int number = 0; number != 1000 && !game_skin; ++number) {
                if (fnv1a(fmt::format("characters/{}/skins/skin{}", champion, number)) != skin.source) continue;
                find_skin(bins.load(hash::Xxh64(fmt::format("data/characters/{}/skins/skin{}.bin", champion, number))));
            }
        }
        if (!game_skin) {
            logw("Skin data of {} names skin {:#010x} as its own, which the game's files don't hold",
                 mod.name,
                 skin.source);
            continue;
        }
        auto const& package_skin = package_bin->file.objects[skin.object];

        auto const real_name = string_of(game_skin->fields, F_SKIN_NAME);
        logi("{} plays {} as the base skin", mod.name, real_name.empty() ? fmt::format("{:#010x}", skin.source) : real_name);
        auto const package_name = string_of(package_skin.fields, F_SKIN_NAME);
        if (!real_name.empty() && !package_name.empty() && !same_text(real_name, package_name)) {
            // The names of the champion's other skins, from the game's DATA/Characters/<champion>/Skins
            auto others = std::vector<std::string>{};
            {
                auto const champion = package_bin->mount.substr(0, package_bin->mount.find('.'));
                auto const game_wad = game.mounts.find(package_bin->mount);
                for (int number = 0; game_wad != game.mounts.end() && number != 1000; ++number) {
                    auto const path = hash::Xxh64(fmt::format("data/characters/{}/skins/skin{}.bin", champion, number));
                    if (!game_wad->second.archive.entries.contains(path)) continue;
                    auto const* bin = bins.load(path);
                    if (!bin) continue;
                    for (auto const& object : bin->file.objects) {
                        if (object.cls != CLS_SKIN_DATA) continue;
                        auto name = string_of(object.fields, F_SKIN_NAME);
                        if (name.empty()) name = champion;  // the game then uses the character's name
                        if (std::none_of(others.begin(), others.end(), [&](auto const& n) { return same_text(n, name); })) {
                            others.push_back(std::move(name));
                        }
                    }
                }
            }
            auto filters = std::size_t{};
            for (auto* bin : loaded) {
                if (auto const count = match_effect_filters(bin->file, real_name, package_name, others)) {
                    bin->changed = true;
                    filters += count;
                }
            }
            if (filters) {
                logi("Matched {} effect filter(s) written for {} to {} in {}", filters, real_name, package_name, mod.name);
            }
        }

        // Effects the server plays only for the skin itself, given to the keys it plays for the base skin
        {
            auto const champion = lower(package_bin->mount.substr(0, package_bin->mount.find('.')));
            auto objects = std::unordered_map<std::uint32_t, Object const*>{};
            for (auto const* bin : loaded) {
                for (auto const& object : bin->file.objects) objects.try_emplace(object.path, &object);
            }
            for (auto const& bin : bins.bins) {
                for (auto const& object : bin.file.objects) {
                    if (&object == game_skin) {
                        for (auto const& o : bin.file.objects) objects.try_emplace(o.path, &o);
                    }
                }
            }
            auto find = [&](std::uint32_t path) -> Object const* {
                auto const it = objects.find(path);
                return it == objects.end() ? nullptr : it->second;
            };
            auto loaded_objects = std::vector<Object const*>{};
            for (auto const& [_, object] : objects) {
                if (object != &package_bin->file.objects[skin.object]) loaded_objects.push_back(object);
            }
            // The base skin's effect map, from the game's own skin0.bin (the package replaces it)
            auto base = std::map<std::uint32_t, std::uint32_t>{};
            if (auto const game_wad = game.mounts.find(package_bin->mount); game_wad != game.mounts.end()) {
                auto const entry = game_wad->second.archive.entries.find(
                    hash::Xxh64(fmt::format("data/characters/{}/skins/skin0.bin", champion)));
                auto const bytes = entry == game_wad->second.archive.entries.end() ? std::nullopt : prop_bytes(entry->second);
                if (bytes) {
                    try {
                        auto const file = parse(*bytes);
                        auto base_objects = std::unordered_map<std::uint32_t, Object const*>{};
                        for (auto const& object : file.objects) base_objects.try_emplace(object.path, &object);
                        auto find_base = [&](std::uint32_t path) -> Object const* {
                            auto const it = base_objects.find(path);
                            return it == base_objects.end() ? nullptr : it->second;
                        };
                        for (auto const& object : file.objects) {
                            if (object.cls == CLS_SKIN_DATA) base = effect_entries(effect_map(object, find_base));
                        }
                    } catch (ParseError const&) {
                    }
                }
            }
            auto const real = effect_entries(effect_map(*game_skin, find));
            auto const* package_map = effect_map(package_bin->file.objects[skin.object], find);
            auto const aliases = base.empty() || real.empty() || !package_map
                                     ? std::map<std::uint32_t, std::uint32_t>{}
                                     : skin_only_effects(real, base, find, loaded_objects, champion);
            // Only keys the package still plays as the base skin does
            auto wanted = std::map<std::uint32_t, std::uint32_t>{};
            for (std::size_t i = 0; package_map && i + 1 < package_map->items.size(); i += 2) {
                auto const alias = aliases.find((std::uint32_t)package_map->items[i].num);
                if (alias != aliases.end() && package_map->items[i + 1].num == base.at(alias->first)) {
                    wanted.insert(*alias);
                }
            }
            if (!wanted.empty()) {
                auto& skin_data = package_bin->file.objects[skin.object];
                auto const resolver_path = (std::uint32_t)find_field(skin_data.fields, F_RESOLVER)->num;
                // The map changed is the package's own: one the game's .bin holds (a package linking the
                // skin's own map) is copied into the package first, the game's left as it is for the
                // players who own the skin
                auto own = std::find_if(package_bin->file.objects.begin(), package_bin->file.objects.end(),
                                        [&](Object const& o) { return o.path == resolver_path; });
                if (own == package_bin->file.objects.end()) {
                    auto copy = *find(resolver_path);
                    copy.path = fnv1a(fmt::format("zushi/{:08x}/resources", skin_data.path));
                    auto const copy_path = copy.path;
                    auto& objects_out = package_bin->file.objects;
                    auto existing = std::find_if(objects_out.begin(), objects_out.end(),
                                                 [&](Object const& o) { return o.path == copy_path; });
                    if (existing != objects_out.end()) {
                        *existing = std::move(copy);
                    } else {
                        objects_out.push_back(std::move(copy));  // after the skin data: its index holds
                    }
                    for (auto& field : objects_out[skin.object].fields) {
                        if (field.name == F_RESOLVER) field.value.num = copy_path;
                    }
                    own = std::find_if(objects_out.begin(), objects_out.end(),
                                       [&](Object const& o) { return o.path == copy_path; });
                }
                auto given = std::size_t{};
                for (auto& field : own->fields) {
                    if (field.name != F_RESOURCE_MAP || field.value.type != T_MAP) continue;
                    for (std::size_t i = 0; i + 1 < field.value.items.size(); i += 2) {
                        auto const alias = wanted.find((std::uint32_t)field.value.items[i].num);
                        if (alias == wanted.end()) continue;
                        field.value.items[i + 1].num = alias->second;
                        ++given;
                    }
                }
                if (given) {
                    package_bin->changed = true;
                    logi("Gave {} effect(s) the server plays only for {} to the keys it plays instead in {}",
                         given,
                         real_name.empty() ? "the skin" : real_name,
                         mod.name);
                }
            }
        }

        try {
            if (unshadow_package_events(package_bin->file.objects[skin.object], mod, game, mod.name)) ++changed_banks;
        } catch (std::exception const& e) {
            logw("Sound events of {} left as they are: {}", mod.name, e.what());
            error::stack().clear();
        }
        try {
            if (restore_sound_layers(package_bin->file.objects[skin.object], *game_skin, mod, game, mod.name)) ++changed_banks;
        } catch (std::exception const& e) {
            // The banks are left as the package ships them
            logw("Sound layers of {} left as they are: {}", mod.name, e.what());
            error::stack().clear();
        }
    }
    return bins.store() + changed_banks;
}
