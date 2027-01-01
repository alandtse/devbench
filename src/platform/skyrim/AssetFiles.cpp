#include "AssetFiles.h"

#include "core/GameText.h"

#include <RE/A/ArchiveStream.h>
#include <RE/B/BSResourceNiBinaryStream.h>
#include <RE/C/CompressedArchiveStream.h>
#include <RE/L/LooseFileStream.h>

#include <algorithm>
#include <array>
#include <optional>

namespace dvb::AssetFiles
{
	namespace
	{
		constexpr std::size_t                kSourceOffsetSE = 0x10;
		constexpr std::size_t                kSourceOffsetAE = 0x18;
		constexpr std::array<std::size_t, 2> kSourceStreams{ 0x08, 0x10 };  // the archive's own file, open for reading

		std::uintptr_t VTable(const RE::BSResource::Stream* a_stream) { return *reinterpret_cast<const std::uintptr_t*>(a_stream); }

		template <std::size_t N>
		bool Is(const RE::BSResource::Stream* a_stream, const std::array<REL::VariantID, N>& a_vtables)
		{
			return std::ranges::any_of(a_vtables, [&](const REL::VariantID& a_id) { return a_id.offset() != 0 && VTable(a_stream) == a_id.address(); });
		}

		bool IsLoose(const RE::BSResource::Stream* a_stream) { return Is(a_stream, RE::VTABLE_BSResource____LooseFileStream); }

		bool IsArchived(const RE::BSResource::Stream* a_stream)
		{
			return Is(a_stream, RE::VTABLE_BSResource__ArchiveStream) || Is(a_stream, RE::VTABLE_BSResource__CompressedArchiveStream);
		}

		std::optional<std::string> ArchiveName(const RE::BSResource::Stream* a_stream)
		{
			RE::BSFixedString name;
			if (!a_stream->DoGetName(name) || !name.c_str())
				return std::nullopt;
			const std::string_view path(name.c_str());
			const auto             file = path.substr(path.find_last_of("\\/") + 1);
			if (file.size() < 4 || _strnicmp(file.data() + file.size() - 4, ".bsa", 4) != 0)
				return std::nullopt;
			return FromGame(file);
		}

		std::optional<std::string> ArchiveOf(const RE::BSResource::Stream* a_stream)
		{
			if (auto name = ArchiveName(a_stream))
				return name;
			const auto* source = *reinterpret_cast<const std::uint8_t* const*>(
				reinterpret_cast<const std::uint8_t*>(a_stream) + (REL::Module::IsAE() ? kSourceOffsetAE : kSourceOffsetSE));
			if (!source)
				return std::nullopt;
			for (const auto offset : kSourceStreams) {
				const auto* stream = *reinterpret_cast<const RE::BSResource::Stream* const*>(source + offset);
				if (stream && IsLoose(stream))
					if (auto name = ArchiveName(stream))
						return name;
			}
			return std::nullopt;
		}
	}

	json Locate(const std::string& a_path)
	{
		const RE::BSResourceNiBinaryStream file(ToGame(a_path));
		const auto*                        stream = file.stream.get();
		if (!stream || !file.good())
			return json{ { "source", "missing" } };
		if (IsLoose(stream))
			return json{ { "source", "loose" } };
		if (!IsArchived(stream))
			return json{ { "source", "other" } };
		const auto archive = ArchiveOf(stream);
		return json{ { "source", "archive" }, { "archive", archive ? json(*archive) : json(nullptr) } };
	}
}
