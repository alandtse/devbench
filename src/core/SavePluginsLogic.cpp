#include "core/SavePluginsLogic.h"

#include "core/FormSearchLogic.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <iterator>
#include <stdexcept>

namespace dvb::SavePluginsLogic
{
	namespace
	{
		constexpr std::string_view kMagic = "TESV_SAVEGAME";
		constexpr std::uint32_t    kSaveVersion = 12;  // SE, AE and VR; the 2011 game wrote 7..9
		constexpr std::uint16_t    kUncompressed = 0;
		constexpr std::uint16_t    kLz4 = 2;
		constexpr std::uint32_t    kMaxHeaderSize = 64 * 1024;
		constexpr std::uint32_t    kMaxScreenshotSide = 8192;
		constexpr std::uint32_t    kScreenshotBytesPerPixel = 4;
		constexpr std::size_t      kHeaderTailSize = 10;       // u32 width, u32 height, u16 compression
		constexpr std::size_t      kPluginInfoPrefixSize = 5;  // u8 form version, u32 plugin info size
		constexpr std::uint8_t     kFirstLightListForm = 78;   // form version from which the light plugin list is stored
		constexpr std::size_t      kLastTableOffsetAt = 4;     // in the file location table after the plugin list
		constexpr std::size_t      kLastTableMinSize = 8;
		constexpr std::uint32_t    kMaxPluginInfoSize = 2 * 1024 * 1024;
		constexpr std::size_t      kLz4MinMatch = 4;
		constexpr std::size_t      kMaxLz4Run = 16 * 1024 * 1024;

		struct FormatError : std::runtime_error
		{
			using std::runtime_error::runtime_error;
		};

		void ReadExact(std::istream& a_in, void* a_to, std::size_t a_size)
		{
			if (a_size > 0 && !a_in.read(static_cast<char*>(a_to), static_cast<std::streamsize>(a_size)))
				throw FormatError("the file is truncated");
		}

		template <class T>
		T ReadPod(std::istream& a_in)
		{
			T value{};
			ReadExact(a_in, &value, sizeof(value));
			return value;
		}

		/// The stream's size; its position is left where it was.
		std::streamoff FileSize(std::istream& a_in)
		{
			const auto at = a_in.tellg();
			a_in.seekg(0, std::ios::end);
			const auto size = a_in.tellg();
			a_in.seekg(at);
			if (!a_in || size < 0)
				throw FormatError("the file size is unknown");
			return size;
		}

		/// The save's body, decoded on demand from the front.
		class Body
		{
		public:
			Body(std::istream& a_in, bool a_compressed) :
				_in(a_in), _compressed(a_compressed)
			{
				if (_compressed) {
					_decodedSize = ReadPod<std::uint32_t>(_in);
					_left = ReadPod<std::uint32_t>(_in);
					const auto start = _in.tellg();
					if (FileSize(_in) - start < static_cast<std::streamoff>(_left))
						throw FormatError("the file is truncated");
				}
			}

			const std::string& Require(std::size_t a_size)
			{
				if (!_compressed && _out.size() < a_size) {
					const auto had = _out.size();
					_out.resize(a_size);
					ReadExact(_in, _out.data() + had, a_size - had);
				}
				if (_compressed && a_size > _decodedSize)
					throw FormatError("the plugin list does not fit in the body");
				while (_out.size() < a_size)
					DecodeSequence();
				return _out;
			}

		private:
			std::uint8_t Byte()
			{
				if (_left == 0)
					throw FormatError("the compressed body ends inside the plugin list");
				--_left;
				return ReadPod<std::uint8_t>(_in);
			}

			std::size_t Length(std::size_t a_nibble)
			{
				std::size_t length = a_nibble;
				if (a_nibble == 15) {
					std::uint8_t more;
					do {
						more = Byte();
						length += more;
						if (length > kMaxLz4Run)
							throw FormatError("the compressed body is corrupt");
					} while (more == 255);
				}
				return length;
			}

			void RequireRoom(std::size_t a_size) const
			{
				if (a_size > _decodedSize - _out.size())
					throw FormatError("the compressed body is corrupt");
			}

			void DecodeSequence()
			{
				const auto token = Byte();
				const auto literals = Length(token >> 4);
				if (literals > _left)
					throw FormatError("the compressed body is corrupt");
				const auto had = _out.size();
				RequireRoom(literals);
				_out.resize(had + literals);
				ReadExact(_in, _out.data() + had, literals);
				_left -= static_cast<std::uint32_t>(literals);
				if (_left == 0)
					return;
				const std::size_t low = Byte();
				const std::size_t offset = low | static_cast<std::size_t>(Byte()) << 8;
				if (offset == 0 || offset > _out.size())
					throw FormatError("the compressed body is corrupt");
				const auto match = Length(token & 15) + kLz4MinMatch;
				RequireRoom(match);
				for (std::size_t i = 0; i < match; ++i)
					_out.push_back(_out[_out.size() - offset]);
			}

			std::istream& _in;
			bool          _compressed;
			std::uint32_t _decodedSize{ 0 };
			std::uint32_t _left{ 0 };
			std::string   _out;
		};

		/// Reads the counted name lists inside the plugin info block and never past its end.
		class PluginInfo
		{
		public:
			explicit PluginInfo(std::string_view a_bytes) :
				_bytes(a_bytes) {}

			bool AtEnd() const { return _at == _bytes.size(); }

			template <class T>
			T Pod()
			{
				T value{};
				std::memcpy(&value, Take(sizeof(T)).data(), sizeof(T));
				return value;
			}

			void Names(std::size_t a_count, std::vector<std::string>& a_out)
			{
				for (std::size_t i = 0; i < a_count; ++i)
					a_out.emplace_back(Take(Pod<std::uint16_t>()));
			}

		private:
			std::string_view Take(std::size_t a_size)
			{
				if (_bytes.size() - _at < a_size)
					throw FormatError("the plugin list does not match its stated size");
				const auto taken = _bytes.substr(_at, a_size);
				_at += a_size;
				return taken;
			}

			std::string_view _bytes;
			std::size_t      _at{ 0 };
		};

		/// Leaves a_in at the start of the body and returns the body's compression.
		std::uint16_t SkipToBody(std::istream& a_in)
		{
			char magic[kMagic.size()];
			ReadExact(a_in, magic, sizeof(magic));
			if (std::string_view(magic, sizeof(magic)) != kMagic)
				throw FormatError("not a Skyrim save");
			const auto headerSize = ReadPod<std::uint32_t>(a_in);
			if (headerSize < sizeof(std::uint32_t) + kHeaderTailSize || headerSize > kMaxHeaderSize)
				throw FormatError("the header size is out of range");
			std::string header(headerSize, '\0');
			ReadExact(a_in, header.data(), header.size());

			std::uint32_t version;
			std::memcpy(&version, header.data(), sizeof(version));
			if (version != kSaveVersion)
				throw FormatError(std::format("save version {} is not supported", version));

			const char*   tail = header.data() + header.size() - kHeaderTailSize;
			std::uint32_t width, height;
			std::uint16_t compression;
			std::memcpy(&width, tail, sizeof(width));
			std::memcpy(&height, tail + 4, sizeof(height));
			std::memcpy(&compression, tail + 8, sizeof(compression));
			if (width > kMaxScreenshotSide || height > kMaxScreenshotSide)
				throw FormatError("the screenshot size is out of range");
			a_in.seekg(static_cast<std::streamoff>(width) * height * kScreenshotBytesPerPixel, std::ios::cur);
			if (!a_in)
				throw FormatError("the file is truncated");
			return compression;
		}

		std::vector<std::string> ReadPluginNames(std::istream& a_in)
		{
			const auto compression = SkipToBody(a_in);
			if (compression != kUncompressed && compression != kLz4)
				throw FormatError(std::format("compression type {} is not supported", compression));

			Body          body(a_in, compression == kLz4);
			std::uint32_t size;
			std::memcpy(&size, body.Require(kPluginInfoPrefixSize).data() + 1, sizeof(size));
			if (size > kMaxPluginInfoSize)
				throw FormatError("the plugin list size is out of range");

			PluginInfo               info(std::string_view(body.Require(kPluginInfoPrefixSize + size)).substr(kPluginInfoPrefixSize, size));
			std::vector<std::string> names;
			info.Names(info.Pod<std::uint8_t>(), names);
			if (static_cast<std::uint8_t>(body.Require(1)[0]) >= kFirstLightListForm)
				info.Names(info.Pod<std::uint16_t>(), names);
			if (!info.AtEnd())
				throw FormatError("the plugin list does not match its stated size");
			if (names.empty())
				throw FormatError("the plugin list is empty");

			if (compression == kUncompressed) {
				const auto    at = kPluginInfoPrefixSize + size + kLastTableOffsetAt;
				std::uint32_t lastTable;
				std::memcpy(&lastTable, body.Require(at + sizeof(lastTable)).data() + at, sizeof(lastTable));
				if (FileSize(a_in) < static_cast<std::streamoff>(lastTable) + static_cast<std::streamoff>(kLastTableMinSize))
					throw FormatError("the file is truncated");
			}
			return names;
		}
	}

	ReadResult ReadPlugins(std::istream& a_in)
	{
		try {
			return { ReadPluginNames(a_in), {} };
		} catch (const FormatError& e) {
			return { std::nullopt, e.what() };
		}
	}

	std::vector<std::string> Missing(const std::vector<std::string>& a_saved, const std::vector<std::string>& a_loaded)
	{
		std::vector<std::string> missing;
		std::ranges::copy_if(a_saved, std::back_inserter(missing), [&](const std::string& a_name) {
			return std::ranges::none_of(a_loaded, [&](const std::string& a_other) { return FormSearchLogic::EqualsCI(a_name, a_other); });
		});
		return missing;
	}
}
