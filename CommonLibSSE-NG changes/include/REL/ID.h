#pragma once

#include "REL/Module.h"

#include <optional>

namespace REL
{
    namespace detail
    {
        class memory_map
        {
        public:
            memory_map() noexcept = default;
            memory_map(const memory_map&) = delete;

            memory_map(memory_map&& a_rhs) noexcept:
                _mapping(a_rhs._mapping),
                _view(a_rhs._view)
            {
                a_rhs._mapping = nullptr;
                a_rhs._view = nullptr;
            }

            ~memory_map() { close(); }

            memory_map &operator=(const memory_map&) = delete;

            memory_map &operator=(memory_map&& a_rhs) noexcept
            {
                if (this != std::addressof(a_rhs)) {
                    _mapping = a_rhs._mapping;
                    a_rhs._mapping = nullptr;

                    _view = a_rhs._view;
                    a_rhs._view = nullptr;
                }

                return *this;
            }

            [[nodiscard]] void* data() noexcept { return _view; }

            bool open(stl::zwstring a_name, std::size_t a_size);

            bool create(stl::zwstring a_name, std::size_t a_size);

            void close();

        private:
            void* _mapping{nullptr};
            void* _view{nullptr};
        };
    }

    class IDDatabase
    {
    private:
        struct mapping_t
        {
            std::uint64_t id;
            std::uint64_t offset;
        };

    public:
        enum class Format
        {
            SSEv1,
            SSEv2,
            VR
        };

        class Offset2ID
        {
        public:
            using value_type = mapping_t;
            using container_type = std::vector<value_type>;
            using size_type = typename container_type::size_type;
            using const_iterator = typename container_type::const_iterator;
            using const_reverse_iterator = typename container_type::const_reverse_iterator;

            template<class ExecutionPolicy>
            explicit Offset2ID(ExecutionPolicy&& a_policy)
            requires(std::is_execution_policy_v<std::decay_t<ExecutionPolicy>>)
            {
                const std::span<const mapping_t> id2offset = IDDatabase::get()._id2offset;
                _offset2id.reserve(id2offset.size());
                _offset2id.insert(_offset2id.begin(), id2offset.begin(), id2offset.end());
                std::sort(a_policy, _offset2id.begin(), _offset2id.end(), [](auto &&a_lhs, auto &&a_rhs) {
                        return a_lhs.offset < a_rhs.offset;
                });
            }

            Offset2ID() :
                Offset2ID(std::execution::sequenced_policy{})
            {}

            [[nodiscard]] std::uint64_t operator()(std::size_t a_offset) const
            {
                const mapping_t elem{0, a_offset};
                const auto it = std::lower_bound(
                        _offset2id.begin(),
                        _offset2id.end(),
                        elem,
                        [](auto &&a_lhs, auto &&a_rhs) {
                            return a_lhs.offset < a_rhs.offset;
                        });
                if (it == _offset2id.end()) {
                    stl::report_and_fail(
                            std::format(
                                    "Failed to find the offset within the database: 0x{:08X}"sv,
                                    a_offset));
                }

                return it->id;
            }

            [[nodiscard]] const_iterator begin() const noexcept { return _offset2id.begin(); }
            [[nodiscard]] const_iterator cbegin() const noexcept { return _offset2id.cbegin(); }
            [[nodiscard]] const_iterator end() const noexcept { return _offset2id.end(); }
            [[nodiscard]] const_iterator cend() const noexcept { return _offset2id.cend(); }
            [[nodiscard]] const_reverse_iterator rbegin() const noexcept { return _offset2id.rbegin(); }
            [[nodiscard]] const_reverse_iterator crbegin() const noexcept { return _offset2id.crbegin(); }
            [[nodiscard]] const_reverse_iterator rend() const noexcept { return _offset2id.rend(); }
            [[nodiscard]] const_reverse_iterator crend() const noexcept { return _offset2id.crend(); }
            [[nodiscard]] size_type size() const noexcept { return _offset2id.size(); }

        private:
            container_type _offset2id;
        };

        [[nodiscard]] static IDDatabase& get()
        {
            if (_initialized.load(std::memory_order_acquire)) {
                return _instance;
            }
            std::scoped_lock lock(_initLock);
            if (!_initialized.load(std::memory_order_relaxed)) {
                _instance.load();
                _initialized.store(true, std::memory_order_release);
            }
            return _instance;
        }

        // Recoiling Buns loads the complete binary table before SKSE::Init can take the fatal path.
        [[nodiscard]] static bool try_load(stl::zwstring a_path, Version a_version, std::uint8_t a_format, std::string& a_error);

#ifdef ENABLE_COMMONLIBSSE_TESTING
        [[nodiscard]] static bool inject(std::wstring_view a_filePath, Format a_format)
        {
            return inject(a_filePath, a_format, Module::get().version());
        }

        [[nodiscard]] static bool inject(std::wstring_view a_filePath, Format a_format, Version a_version)
        {
            _initialized = true;
            _instance.clear();
            switch (a_format) {
                case Format::SSEv1:
                    return _instance.load_file(a_filePath.data(), a_version, 1, false);
                case Format::SSEv2:
                    return _instance.load_file(a_filePath.data(), a_version, 2, false);
#ifdef ENABLE_SKYRIM_VR
                case Format::VR:
                    return _instance.load_csv(a_filePath.data(), a_version, false);
#endif
                default:
                    return false;
            }
        }

        static void reset()
        {
            _instance.clear();
            _initialized = false;
        }
#endif

        [[nodiscard]] std::optional<std::size_t> find_offset(std::uint64_t a_id) const noexcept
        {
            const auto it = std::lower_bound(
                    _id2offset.begin(),
                    _id2offset.end(),
                    a_id,
                    [](const mapping_t& a_lhs, std::uint64_t a_rhs) {
                        return a_lhs.id < a_rhs;
                    });
            if (it == _id2offset.end() || it->id != a_id) return std::nullopt;
            return static_cast<std::size_t>(it->offset);
        }

        [[nodiscard]] bool offsets_within(std::size_t a_imageSize) const noexcept
        {
            return !_id2offset.empty() && std::all_of(_id2offset.begin(), _id2offset.end(), [a_imageSize](const mapping_t& a_entry) {
                return a_entry.offset > 0 && a_entry.offset < a_imageSize;
            });
        }

        [[nodiscard]] inline std::size_t id2offset(std::uint64_t a_id) const
        {
            if (const auto offset = find_offset(a_id)) return *offset;
            stl::report_and_fail(
                std::format(
                    "Failed to find the id within the address library: {}\n"
                    "This means this script extender plugin is incompatible with the address "
                    "library for this version of the game, and thus does not support it."sv,
                    a_id));
        }

    private:
        friend class Module;

        class istream_t
        {
        public:
            using stream_type = std::ifstream;
            using pointer = stream_type *;
            using const_pointer = const stream_type *;
            using reference = stream_type &;
            using const_reference = const stream_type &;

            inline istream_t(stl::zwstring a_filename, std::ios_base::openmode a_mode) :
                _stream(a_filename.data(), a_mode)
            {
                if (!_stream.is_open()) {
                    throw std::runtime_error("failed to open address library file");
                }

                _stream.exceptions(std::ios::badbit | std::ios::failbit | std::ios::eofbit);
            }

            inline void ignore(std::streamsize a_count) { _stream.ignore(a_count); }

            [[nodiscard]] std::streamoff remaining()
            {
                const auto start = _stream.tellg();
                _stream.seekg(0, std::ios::end);
                const auto end = _stream.tellg();
                _stream.seekg(start);
                return end - start;
            }

            // CHANGE: one block read (the format-5 table)
            inline void readbytes(void *a_dst, std::size_t a_count)
            {
                _stream.read(static_cast<char *>(a_dst), static_cast<std::streamsize>(a_count));
            }

            template<class T>
            inline void readin(T &a_val)
            {
                _stream.read(reinterpret_cast<char *>(std::addressof(a_val)), sizeof(T));
            }

            template<
                    class T,
                    std::enable_if_t<
                            std::is_arithmetic_v<T>,
                            int> = 0>
            inline T readout()
            {
                T val{};
                readin(val);
                return val;
            }

        private:
            stream_type _stream;
        };

        class header_t
        {
        public:
            // CHANGE (see CHANGES.txt): an AE library may also be format 5 - Address Library All
            // in One v13's files for 1.7.x: version[4], a fixed 64-byte name, the pointer size, a reserved 0, the id
            // count, then one uint32 offset per id (0 = no such id). Expecting 2 accepts 2 or 5; format() says which.
            void read(istream_t &a_in, std::uint8_t a_formatVersion)
            {
                std::int32_t format{};
                a_in.readin(format);
                if (format != a_formatVersion && !(a_formatVersion == 2 && format == 5)) {
                    throw std::runtime_error(std::format("unsupported address library format {}", format));
                }

                _format = format;
                std::int32_t version[4]{};
                a_in.readin(version);
                if (format == 5) {
                    a_in.ignore(64);
                    a_in.readin(_pointerSize);
                    a_in.readin(_reserved);
                    a_in.readin(_addressCount);
                } else {
                    std::int32_t nameLen{};
                    a_in.readin(nameLen);
                    if (nameLen < 0 || nameLen > 0x1000) throw std::runtime_error("invalid address library name length");
                    a_in.ignore(nameLen);
                    a_in.readin(_pointerSize);
                    a_in.readin(_addressCount);
                }

                for (std::size_t i = 0; i < std::extent_v<decltype(version)>; ++i) {
                    if (version[i] < 0 || version[i] > UINT16_MAX) throw std::runtime_error("invalid address library version");
                    _version[i] = static_cast<std::uint16_t>(version[i]);
                }
            }

            [[nodiscard]] std::size_t address_count() const noexcept { return static_cast<std::size_t>(_addressCount); }

            [[nodiscard]] std::uint64_t pointer_size() const noexcept { return static_cast<std::uint64_t>(_pointerSize); }

            [[nodiscard]] Version version() const noexcept { return _version; }

            [[nodiscard]] std::int32_t format() const noexcept { return _format; }

            [[nodiscard]] std::int32_t reserved() const noexcept { return _reserved; }

        private:
            Version      _version;
            std::int32_t _format{0};
            std::int32_t _pointerSize{0};
            std::int32_t _reserved{0};
            std::int32_t _addressCount{0};
        };

        IDDatabase() = default;
        IDDatabase(const IDDatabase&) = delete;
        IDDatabase(IDDatabase&&) = delete;

        ~IDDatabase() = default;

        IDDatabase& operator=(const IDDatabase&) = delete;
        IDDatabase& operator=(IDDatabase&&) = delete;

        void load()
        {
            const auto version = Module::get().version();
#ifdef ENABLE_SKYRIM_VR
            if SKYRIM_REL_CONSTEXPR (Module::IsVR()) {
                const auto filename =
                        stl::utf8_to_utf16(
                                std::format("Data/SKSE/Plugins/version-{}.csv"sv, version.string()))
                                .value_or(L"<unknown filename>"s);
                load_csv(filename, version, true);
            } else {
#endif
                const auto filename =
                        stl::utf8_to_utf16(
                            Module::IsAE() ?
                                std::format("Data/SKSE/Plugins/versionlib-{}.bin"sv, version.string()) :
                                std::format("Data/SKSE/Plugins/version-{}.bin"sv, version.string()))
                                .value_or(L"<unknown filename>"s);
                load_file(filename, version, Module::IsAE() ? 2 : 1, true);
#ifdef ENABLE_SKYRIM_VR
            }
#endif
        }

        bool load_file(stl::zwstring a_filename, Version a_version, std::uint8_t a_formatVersion, bool a_failOnError, std::string* a_error = nullptr);

#ifdef ENABLE_SKYRIM_VR
        bool load_csv(stl::zwstring a_filename, Version a_version, bool a_failOnError);
#endif

        static void unpack_file(istream_t &a_in, header_t a_header, std::span<mapping_t> a_mappings)
        {
            const auto add = [](std::uint64_t a_base, std::uint64_t a_delta) {
                if (a_delta > UINT64_MAX - a_base) throw std::runtime_error("address library delta overflows");
                return a_base + a_delta;
            };
            const auto subtract = [](std::uint64_t a_base, std::uint64_t a_delta) {
                if (a_delta > a_base) throw std::runtime_error("address library delta underflows");
                return a_base - a_delta;
            };
            std::uint8_t type = 0;
            std::uint64_t id = 0;
            std::uint64_t offset = 0;
            std::uint64_t prevID = 0;
            std::uint64_t prevOffset = 0;
            for (auto& mapping: a_mappings) {
                a_in.readin(type);
                const auto lo = static_cast<std::uint8_t>(type & 0xF);
                const auto hi = static_cast<std::uint8_t>(type >> 4);

                switch (lo) {
                    case 0:
                        a_in.readin(id);
                        break;
                    case 1:
                        id = add(prevID, 1);
                        break;
                    case 2:
                        id = add(prevID, a_in.readout<std::uint8_t>());
                        break;
                    case 3:
                        id = subtract(prevID, a_in.readout<std::uint8_t>());
                        break;
                    case 4:
                        id = add(prevID, a_in.readout<std::uint16_t>());
                        break;
                    case 5:
                        id = subtract(prevID, a_in.readout<std::uint16_t>());
                        break;
                    case 6:
                        id = a_in.readout<std::uint16_t>();
                        break;
                    case 7:
                        id = a_in.readout<std::uint32_t>();
                        break;
                    default:
                        throw std::runtime_error("invalid address library record");
                }

                const std::uint64_t tmp = (hi & 8) != 0 ? (prevOffset / a_header.pointer_size()) : prevOffset;

                switch (hi & 7) {
                    case 0:
                        a_in.readin(offset);
                        break;
                    case 1:
                        offset = add(tmp, 1);
                        break;
                    case 2:
                        offset = add(tmp, a_in.readout<std::uint8_t>());
                        break;
                    case 3:
                        offset = subtract(tmp, a_in.readout<std::uint8_t>());
                        break;
                    case 4:
                        offset = add(tmp, a_in.readout<std::uint16_t>());
                        break;
                    case 5:
                        offset = subtract(tmp, a_in.readout<std::uint16_t>());
                        break;
                    case 6:
                        offset = a_in.readout<std::uint16_t>();
                        break;
                    case 7:
                        offset = a_in.readout<std::uint32_t>();
                        break;
                    default:
                        throw std::runtime_error("invalid address library record");
                }

                if ((hi & 8) != 0) {
                    if (offset > UINT64_MAX / a_header.pointer_size())
                        throw std::runtime_error("address library offset overflows");
                    offset *= a_header.pointer_size();
                }

                mapping = {id, offset};

                prevOffset = offset;
                prevID = id;
            }

        }

        // CHANGE (see CHANGES.txt): format 5 = one uint32 offset per id, 0 = no such id. Read in
        // one block, then every present id becomes a mapping (already in id order: id2offset's binary search works).
        static constexpr std::size_t kMaxIds = 16u * 1024u * 1024u;   // a sane bound for a corrupt count

        static void unpack_flat(istream_t &a_in, std::size_t a_count, std::vector<mapping_t>& a_mappings)
        {
            std::vector<std::uint32_t> raw(a_count);
            a_in.readbytes(raw.data(), a_count * sizeof(std::uint32_t));
            std::size_t present = 0;
            for (const auto off : raw) {
                present += off != 0;
            }
            if (present == 0) {
                throw std::runtime_error("the address library holds no IDs");
            }
            a_mappings.reserve(present);
            for (std::size_t i = 0; i < a_count; ++i) {
                if (raw[i] != 0) {
                    a_mappings.push_back({ static_cast<std::uint64_t>(i), static_cast<std::uint64_t>(raw[i]) });
                }
            }
        }

        void clear()
        {
            _mmap.close();
            _id2offset = {};
            _own.clear();
            _own.shrink_to_fit();
        }

        static IDDatabase              _instance;
        static inline std::atomic_bool _initialized{false};
        static inline std::mutex       _initLock;
        detail::memory_map             _mmap;
        std::span<mapping_t>           _id2offset;
        std::vector<mapping_t>         _own;   // publish binary tables only after validating the entire file
    };

    class ID
    {
    public:
        constexpr ID() noexcept = default;

        explicit constexpr ID(std::uint64_t a_id) noexcept:
            _id(a_id)
        {}

        constexpr ID &operator=(std::uint64_t a_id) noexcept
        {
            _id = a_id;
            return *this;
        }

        [[nodiscard]] std::uintptr_t address() const { return base() + offset(); }

        [[nodiscard]] constexpr std::uint64_t id() const noexcept { return _id; }

        [[nodiscard]] std::size_t offset() const { return IDDatabase::get().id2offset(_id); }

    private:
        [[nodiscard]] static std::uintptr_t base() { return Module::get().base(); }

        std::uint64_t _id{0};
    };

    class RelocationID
    {
    public:
        constexpr RelocationID() noexcept = default;

        explicit constexpr RelocationID(
            [[maybe_unused]] std::uint64_t a_seID,
            [[maybe_unused]] std::uint64_t a_aeID) noexcept
        {
#ifdef ENABLE_SKYRIM_SE
            _seID = a_seID;
#endif
#ifdef ENABLE_SKYRIM_AE
            _aeID = a_aeID;
#endif
#ifdef ENABLE_SKYRIM_VR
            _vrID = a_seID;
#endif
        }

        explicit constexpr RelocationID(
            [[maybe_unused]] std::uint64_t a_seID,
            [[maybe_unused]] std::uint64_t a_aeID,
            [[maybe_unused]] std::uint64_t a_vrID) noexcept
        {
#ifdef ENABLE_SKYRIM_SE
            _seID = a_seID;
#endif
#ifdef ENABLE_SKYRIM_AE
            _aeID = a_aeID;
#endif
#ifdef ENABLE_SKYRIM_VR
            _vrID = a_vrID;
#endif
        }

        [[nodiscard]] std::uintptr_t address() const
        {
            auto thisOffset = offset();
            return thisOffset ? base() + thisOffset : 0;
        }

        [[nodiscard]] std::size_t offset() const
        {
            auto thisID = id();
            return thisID ? IDDatabase::get().id2offset(thisID) : 0;
        }

        [[nodiscard]] SKYRIM_REL std::uint64_t id() const noexcept
        {
            switch (Module::GetRuntime()) {
#ifdef ENABLE_SKYRIM_AE
                case Module::Runtime::AE:
                    return _aeID;
#endif
#ifdef ENABLE_SKYRIM_SE
                case Module::Runtime::SE:
                    return _seID;
#endif
#ifdef ENABLE_SKYRIM_VR
                case Module::Runtime::VR:
                    return _vrID;
#endif
                default:
                    return 0;
            }
        }

        [[nodiscard]] SKYRIM_REL explicit operator ID() const noexcept {
            return ID(id());
        }

    private:
        [[nodiscard]] static std::uintptr_t base() { return Module::get().base(); }

#ifdef ENABLE_SKYRIM_SE
        std::uint64_t _seID{0};
#endif
#ifdef ENABLE_SKYRIM_AE
        std::uint64_t _aeID{0};
#endif
#ifdef ENABLE_SKYRIM_VR
        std::uint64_t _vrID{0};
#endif
    };

    class VariantID
    {
    public:
        constexpr VariantID() noexcept = default;

        explicit constexpr VariantID(
            [[maybe_unused]] std::uint64_t a_seID,
            [[maybe_unused]] std::uint64_t a_aeID,
            [[maybe_unused]] std::uint64_t a_vrOffset) noexcept
        {
#ifdef ENABLE_SKYRIM_SE
            _seID = a_seID;
#endif
#ifdef ENABLE_SKYRIM_AE
            _aeID = a_aeID;
#endif
#ifdef ENABLE_SKYRIM_VR
            _vrOffset = a_vrOffset;
#endif
        }

        [[nodiscard]] std::uintptr_t address() const
        {
            auto thisOffset = offset();
            return thisOffset ? base() + thisOffset : 0;
        }

        [[nodiscard]] std::size_t offset() const
        {
#ifdef ENABLE_SKYRIM_VR
            if SKYRIM_REL_VR_CONSTEXPR (Module::IsVR()) return _vrOffset;
#endif
            const auto thisID = id();
            return thisID ? IDDatabase::get().id2offset(thisID) : 0;
        }

        [[nodiscard]] SKYRIM_REL std::uint64_t id() const noexcept
        {
            switch (Module::GetRuntime()) {
#ifdef ENABLE_SKYRIM_AE
                case Module::Runtime::AE:
                    return _aeID;
#endif
#ifdef ENABLE_SKYRIM_SE
                case Module::Runtime::SE:
                    return _seID;
#endif
                default:
                    return 0;
            }
        }

    private:
        [[nodiscard]] static std::uintptr_t base() { return Module::get().base(); }

#ifdef ENABLE_SKYRIM_SE
        std::uint64_t _seID{0};
#endif
#ifdef ENABLE_SKYRIM_AE
        std::uint64_t _aeID{0};
#endif
#ifdef ENABLE_SKYRIM_VR
        std::uint64_t _vrOffset{0};
#endif
    };
}
