#include "REL/ID.h"

#include "REX/W32/KERNEL32.h"

#ifdef ENABLE_SKYRIM_VR
#include <rapidcsv.h>
#endif

namespace REL
{
	namespace detail
	{
		bool memory_map::open(stl::zwstring a_name, std::size_t a_size)
		{
			close();

			REX::W32::ULARGE_INTEGER bytes;
			bytes.value = a_size;

			_mapping = REX::W32::OpenFileMappingW(
				REX::W32::FILE_MAP_READ | REX::W32::FILE_MAP_WRITE,
				false,
				a_name.data());
			if (!_mapping) {
				close();
				return false;
			}

			_view = REX::W32::MapViewOfFile(
				_mapping,
				REX::W32::FILE_MAP_READ | REX::W32::FILE_MAP_WRITE,
				0,
				0,
				bytes.value);
			if (!_view) {
				close();
				return false;
			}

			return true;
		}

		bool memory_map::create(stl::zwstring a_name, std::size_t a_size)
		{
			close();

			REX::W32::ULARGE_INTEGER bytes;
			bytes.value = a_size;

			_mapping = REX::W32::OpenFileMappingW(
				REX::W32::FILE_MAP_READ | REX::W32::FILE_MAP_WRITE,
				false,
				a_name.data());
			if (!_mapping) {
				_mapping = REX::W32::CreateFileMappingW(
					REX::W32::INVALID_HANDLE_VALUE,
					nullptr,
					REX::W32::PAGE_READWRITE,
					bytes.hi,
					bytes.lo,
					a_name.data());
				if (!_mapping) {
					return false;
				}
			}

			_view = REX::W32::MapViewOfFile(
				_mapping,
				REX::W32::FILE_MAP_READ | REX::W32::FILE_MAP_WRITE,
				0,
				0,
				bytes.value);
			if (!_view) {
				return false;
			}

			return true;
		}

		void memory_map::close()
		{
			if (_view) {
				REX::W32::UnmapViewOfFile(static_cast<const void*>(_view));
				_view = nullptr;
			}

			if (_mapping) {
				REX::W32::CloseHandle(_mapping);
				_mapping = nullptr;
			}
		}
	}

	IDDatabase IDDatabase::_instance;

	bool IDDatabase::try_load(stl::zwstring a_path, Version a_version, std::uint8_t a_format, std::string& a_error)
	{
		std::scoped_lock lock(_initLock);
		a_error.clear();
		if (_initialized.load(std::memory_order_relaxed)) return true;
		if (!_instance.load_file(a_path, a_version, a_format, false, &a_error)) return false;
		_initialized.store(true, std::memory_order_release);
		return true;
	}

	bool IDDatabase::load_file(stl::zwstring a_filename, Version a_version, std::uint8_t a_formatVersion, bool a_failOnError, std::string* a_error)
	{
		try {
			istream_t in(a_filename.data(), std::ios::in | std::ios::binary);
			header_t header;
			header.read(in, a_formatVersion);
			if (header.version() != a_version) throw std::runtime_error("address library version mismatch");
			const auto count = header.address_count();
			if (header.pointer_size() != 8 || count == 0 || count > kMaxIds || header.reserved() != 0) {
				throw std::runtime_error("invalid address library header");
			}
			const auto remaining = in.remaining();
			std::vector<mapping_t> mappings;
			if (header.format() == 5) {
				if (remaining != static_cast<std::streamoff>(count * sizeof(std::uint32_t))) {
					throw std::runtime_error("address library size does not match its header");
				}
				unpack_flat(in, count, mappings);
			} else {
				if (remaining < static_cast<std::streamoff>(count)) {
					throw std::runtime_error("address library records are truncated");
				}
				mappings.resize(count);
				unpack_file(in, header, mappings);
				if (in.remaining() != 0) throw std::runtime_error("unexpected bytes after address library records");
				std::ranges::sort(mappings, {}, &mapping_t::id);
				if (std::adjacent_find(mappings.begin(), mappings.end(), [](const mapping_t& a, const mapping_t& b) { return a.id == b.id; }) != mappings.end()) {
					throw std::runtime_error("address library contains duplicate IDs");
				}
			}
			// Validate the actual file before publishing a table, regardless of other plugins' shared mappings.
			_own = std::move(mappings);
			_id2offset = _own;
		} catch (const std::exception& e) {
			if (a_failOnError) stl::report_and_fail(e.what());
			if (a_error) *a_error = e.what();
			return false;
		}
		return true;
	}

#ifdef ENABLE_SKYRIM_VR
	bool IDDatabase::load_csv(stl::zwstring a_filename, Version a_version, bool a_failOnError)
	{
		auto nstring = SKSE::stl::utf16_to_utf8(a_filename).value_or(""s);
		if (!std::filesystem::exists(nstring)) {
			return stl::report_and_error(
					std::format("Required VR Address Library file {} does not exist"sv, nstring),
					a_failOnError);
		}

		rapidcsv::Document in(nstring);
		std::size_t id, address_count;
		std::string version, offset;
		auto mapname = L"CommonLibSSEOffsets-v2-"s;
		mapname += a_version.wstring();
		address_count = in.GetCell<std::size_t>(0, 0);
		version = in.GetCell<std::string>(1, 0);
		const auto byteSize = static_cast<std::size_t>(address_count * sizeof(mapping_t));
		if (!_mmap.open(mapname, byteSize) &&
			!_mmap.create(mapname, byteSize)) {
			return stl::report_and_error("failed to create shared mapping"sv, a_failOnError);
		}

		_id2offset = {static_cast<mapping_t *>(_mmap.data()), static_cast<std::size_t>(address_count)};
		if (in.GetRowCount() > address_count + 1) {
			return stl::report_and_error(
					std::format("VR Address Library {} tried to exceed {} allocated entries."sv,
								version, address_count), a_failOnError);
		} else if (in.GetRowCount() < address_count + 1) {
			return stl::report_and_error(
					std::format("VR Address Library {} loaded only {} entries but expected {}. Please redownload."sv,
								version, in.GetRowCount() - 1, address_count), a_failOnError);
		}

		std::size_t index = 1;
		for (; index < in.GetRowCount(); ++index) {
			id = in.GetCell<std::size_t>(0, index);
			offset = in.GetCell<std::string>(1, index);
			_id2offset[index - 1] = {static_cast<std::uint64_t>(id),
										static_cast<std::uint64_t>(std::stoul(offset, nullptr, 16))};
		}

		std::sort(_id2offset.begin(),_id2offset.end(), [](auto&& a_lhs, auto&& a_rhs) {
			return a_lhs.id < a_rhs.id;
		});

		return true;
	}
#endif
}
