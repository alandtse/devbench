#include "MenuEntries.h"
#include "GameEvents.h"

#include "core/GameText.h"
#include "core/GfxLogic.h"
#include "core/MainThread.h"
#include "core/MenuEntriesLogic.h"
#include "core/ModalLogic.h"

#include <algorithm>
#include <string>
#include <vector>

namespace dvb::MenuEntries
{
	namespace
	{
		constexpr std::size_t kMaxClips = 4000;  // an open inventory has a few hundred
		constexpr int         kMaxParents = 64;

		struct Found
		{
			std::string                menu;
			RE::GPtr<RE::GFxMovieView> movie;  ///< before the values that live in it
			std::vector<List>          lists;
			std::vector<RE::GFxValue>  clips;  ///< the list object of each entry in `lists`
		};

		struct Clip
		{
			RE::GFxValue value;
			std::string  path;
		};

		RE::GFxValue Member(const RE::GFxValue& a_object, const char* a_name)
		{
			RE::GFxValue out;
			// GFxValue only asserts its type: a member lookup on a number crashes in release.
			if (a_object.IsObject())
				a_object.GetMember(a_name, &out);
			return out;
		}

		std::string Text(const RE::GFxValue& a_value)
		{
			if (a_value.IsString() && a_value.GetString())
				return CleanText(GfxLogic::ToUtf8(a_value.GetString()));
			if (a_value.IsStringW() && a_value.GetStringW())
				return CleanText(SKSE::stl::utf16_to_utf8(a_value.GetStringW()).value_or(""));
			return {};
		}

		bool IsTrue(const RE::GFxValue& a_value) { return a_value.IsBool() && a_value.GetBool(); }

		// A clip is on screen only when every clip around it is.
		bool IsVisible(const RE::GFxValue& a_clip)
		{
			RE::GFxValue clip = a_clip;
			for (int i = 0; i < kMaxParents && clip.IsDisplayObject(); ++i) {
				RE::GFxValue::DisplayInfo info;
				if (clip.GetDisplayInfo(&info) && (!info.GetVisible() || info.GetAlpha() <= 0.0))
					return false;
				clip = Member(clip, "_parent");
			}
			return true;
		}

		// The dialogue menu drops presses for the first moment of every line; its flag is above the holder of the list.
		bool AllowsProgress(const RE::GFxValue& a_clip)
		{
			RE::GFxValue clip = a_clip;
			for (int i = 0; i < kMaxParents && clip.IsDisplayObject(); ++i) {
				if (const auto allow = Member(clip, "bAllowProgress"); allow.IsBool())
					return allow.GetBool();
				clip = Member(clip, "_parent");
			}
			return true;
		}

		// The race menu's lists: no row to press, its pages, races and sliders follow the highlighted row.
		bool FollowsHighlight(const RE::GFxValue& a_list)
		{
			return !a_list.HasMember("doSetSelectedIndex") && a_list.HasMember("moveListDown") && a_list.HasMember("UpdateList") && a_list.HasMember("dispatchEvent");
		}

		Entry ReadEntry(const RE::GFxValue& a_entry, int a_index)
		{
			if (!a_entry.IsObject())
				return { a_index, Text(a_entry) };
			Entry out;
			out.index = a_index;
			out.text = Text(Member(a_entry, "text"));
			if (out.text.empty())
				out.text = Text(Member(a_entry, "name"));
			const auto enabled = Member(a_entry, "enabled");
			const auto flag = Member(a_entry, "filterFlag");
			const auto keep = Member(a_entry, "bDontHide");
			// A category without items: the game leaves it out, SkyUI greys it out.
			const bool emptyCategory = flag.IsNumber() && flag.GetNumber() == 0.0 && keep.IsBool() && !keep.GetBool();
			out.enabled = !emptyCategory && !IsTrue(Member(a_entry, "disabled")) && (!enabled.IsBool() || enabled.GetBool());
			return out;
		}

		// An inventory keeps every item in its list and draws those the chosen category's filter lets through.
		class Filter
		{
		public:
			explicit Filter(const RE::GFxValue& a_list) :
				m_vanilla(Member(a_list, "filterer")),
				m_skyui(Member(Member(a_list, "listEnumeration"), "_filteredData").IsArray()),
				m_page(Member(a_list, "iItemFilter")) {}

			bool Shows(const RE::GFxValue& a_entry)
			{
				if (m_skyui)
					return Member(a_entry, "filteredIndex").IsNumber();
				if (const auto flag = Member(a_entry, "filterFlag"); m_page.IsNumber() && flag.IsNumber())  // the race menu's sliders
					return (static_cast<std::int64_t>(flag.GetNumber()) & static_cast<std::int64_t>(m_page.GetNumber())) != 0;
				RE::GFxValue matches;
				return !m_vanilla.IsObject() || !m_vanilla.Invoke("EntryMatchesFilter", &matches, &a_entry, 1) || !matches.IsBool() || matches.GetBool();
			}

		private:
			RE::GFxValue m_vanilla;
			bool         m_skyui;
			RE::GFxValue m_page;
		};

		// The game's lists and SkyUI's both keep their entries in `entryList`; only the name of the selection differs.
		bool ReadList(const Clip& a_clip, List& a_out)
		{
			const auto entries = Member(a_clip.value, "entryList");
			if (!entries.IsArray())
				return false;
			auto selected = Member(a_clip.value, "iSelectedIndex");
			if (!selected.IsNumber())
				selected = Member(a_clip.value, "selectedIndex");
			if (!selected.IsNumber())
				return false;
			a_out.path = a_clip.path;
			a_out.selected = static_cast<int>(selected.GetNumber());
			a_out.acceptsInput = ((a_clip.value.HasMember("doSetSelectedIndex") && a_clip.value.HasMember("onItemPress")) || FollowsHighlight(a_clip.value)) &&
			                     !IsTrue(Member(a_clip.value, "bDisableInput")) && !IsTrue(Member(a_clip.value, "disableInput")) && AllowsProgress(a_clip.value);
			Filter     filter(a_clip.value);
			const auto size = entries.GetArraySize();
			a_out.entries.reserve(size);
			for (std::uint32_t i = 0; i < size; ++i) {
				RE::GFxValue entry;
				entries.GetElement(i, &entry);
				if (auto item = ReadEntry(entry, static_cast<int>(i)); !item.text.empty() && filter.Shows(entry))  // no text: a divider
					a_out.entries.push_back(std::move(item));
			}
			return true;
		}

		// The game's menus and SkyUI's share Scaleform's focus handler; a menu without one has no focused list.
		RE::GFxValue FocusedClip(RE::GFxMovieView* a_movie)
		{
			RE::GFxValue handler;
			RE::GFxValue focus;
			if (a_movie->GetVariable(&handler, "_global.gfx.managers.FocusHandler.instance") && handler.IsObject()) {
				const RE::GFxValue controller(0.0);
				handler.Invoke("getFocus", &focus, &controller, 1);
			}
			return focus;
		}

		// Breadth first, so a list that several variables point at is reported under its shortest path.
		void FindLists(RE::GFxMovieView* a_movie, Found& a_out)
		{
			std::vector<Clip> clips(1);
			clips[0].path = "_root";
			if (!a_movie->GetVariable(&clips[0].value, "_root"))
				return;
			const auto focus = FocusedClip(a_movie);
			for (std::size_t i = 0; i < clips.size(); ++i) {
				const Clip clip = clips[i];
				if (List list; ReadList(clip, list)) {
					if (!list.entries.empty() && IsVisible(clip.value)) {
						list.focused = clip.value == focus;
						a_out.lists.push_back(std::move(list));
						a_out.clips.push_back(clip.value);
					}
					continue;  // below a list are only the clips that draw its entries
				}
				clip.value.VisitMembers([&](const char* a_name, const RE::GFxValue& a_member) {
					if (!a_member.IsDisplayObject() || a_name[0] == '_' || clips.size() >= kMaxClips)
						return;
					if (std::ranges::none_of(clips, [&](const Clip& a_seen) { return a_seen.value == a_member; }))
						clips.push_back({ a_member, clip.path + '.' + a_name });
				});
			}
			// The race menu's lists stay on screen behind the field for the name, which has the focus then.
			if (std::ranges::none_of(a_out.lists, &List::focused))
				for (std::size_t i = 0; i < a_out.lists.size(); ++i)
					if (FollowsHighlight(a_out.clips[i]))
						a_out.lists[i].acceptsInput = false;
		}

		std::vector<List> MessageBoxButtons()
		{
			const auto* data = RE::MessageBoxMenu::GetCurrentMessageBoxData();
			if (!data)
				throw ToolError(404, "no active MessageBoxMenu");
			List buttons;
			buttons.path = "buttons";
			for (const auto& button : data->buttonText)
				buttons.entries.push_back({ static_cast<int>(buttons.entries.size()), CleanText(FromGame(button.c_str())) });
			return { std::move(buttons) };
		}

		// The named menu, or the topmost open one that has a list.
		Found Find(const std::string& a_name)
		{
			auto* ui = RE::UI::GetSingleton();
			if (!ui)
				throw ToolError(409, "UI not ready");
			Found out;
			if (!a_name.empty()) {
				const auto menu = ui->GetMenu(a_name);
				if (!menu || !menu->uiMovie)
					throw ToolError(404, "menu not open: " + a_name);
				out.menu = a_name;
				out.movie = menu->uiMovie;
				FindLists(menu->uiMovie.get(), out);
				return out;
			}
			for (auto i = ui->menuStack.size(); i-- > 0;) {
				const auto& menu = ui->menuStack[i];
				if (!menu || !menu->uiMovie)
					continue;
				const auto name = std::ranges::find_if(ui->menuMap, [&](const auto& a_item) { return a_item.second.menu == menu; });
				if (name == ui->menuMap.end() || Modal::IsBenign(name->first.c_str()))
					continue;
				out.menu = name->first.c_str();
				out.movie = menu->uiMovie;
				FindLists(menu->uiMovie.get(), out);
				if (!out.lists.empty() || menu->Modal())
					return out;
			}
			out.menu.clear();
			return out;
		}

		// What an arrow key does to such a list, straight to the row.
		void Highlight(RE::GFxMovieView* a_movie, RE::GFxValue& a_list, int a_index)
		{
			const RE::GFxValue index(static_cast<double>(a_index));
			a_list.SetMember("selectedIndex", index);
			a_list.Invoke("UpdateList");
			a_list.Invoke("UpdateList");  // the first one rounds the slider's value to the step of the slider shown before
			List now;
			if (!ReadList({ a_list, {} }, now) || now.selected != a_index)
				throw ToolError(409, "the list did not accept the selection");
			RE::GFxValue event;
			RE::GFxValue entry;
			a_movie->CreateObject(&event);
			Member(a_list, "entryList").GetElement(static_cast<std::uint32_t>(a_index), &entry);
			event.SetMember("type", RE::GFxValue("listMovedDown"));
			event.SetMember("index", index);
			event.SetMember("entry", entry);
			if (!a_list.Invoke("dispatchEvent", nullptr, &event, 1))
				throw ToolError(422, "the entry was selected but the menu was not told");
		}

		void Press(RE::GFxMovieView* a_movie, RE::GFxValue& a_list, int a_index)
		{
			if (FollowsHighlight(a_list))
				return Highlight(a_movie, a_list, a_index);
			// Menus ignore a "mouse" press (0) on an entry that is not under the pointer.
			const RE::GFxValue keyboard(1.0);
			const RE::GFxValue args[]{ RE::GFxValue(static_cast<double>(a_index)), keyboard };
			a_list.Invoke("doSetSelectedIndex", nullptr, args, 2);
			List now;
			if (!ReadList({ a_list, {} }, now) || now.selected != a_index)
				throw ToolError(409, "the list did not accept the selection; nothing was pressed");
			// The game's lists take (keyboardOrMouse), SkyUI's (index, keyboardOrMouse).
			const bool vanilla = Member(a_list, "iSelectedIndex").IsNumber();
			if (!a_list.Invoke("onItemPress", nullptr, vanilla ? &keyboard : args, vanilla ? 1 : 2))
				throw ToolError(422, "the entry was selected but could not be pressed");
		}

		// A message box is read and answered from the game's own data on the main thread, as `describe` and `accept` do.
		bool IsMessageBox(const std::string& a_name)
		{
			const auto open = GetOpenMenus();
			return std::ranges::find(open, Modal::kMessageBox) != open.end() && (a_name.empty() || a_name == Modal::kMessageBox);
		}

		json OnUiThread(std::function<json()> a_fn)
		{
			return MainThread::RunAndWait(std::move(a_fn), std::chrono::milliseconds(5000), nullptr, MainThread::Queue::kUi);
		}

		json Report(const std::string& a_menu, const std::vector<List>& a_lists, const Match& a_match)
		{
			const auto& list = a_lists[a_match.list];
			const auto& [index, text, enabled] = list.entries[a_match.entry];
			logs::info("devbench: menu choose '{}' in {}", text, a_menu);
			return { { "chosen", text }, { "menu", a_menu }, { "list", list.path }, { "index", index } };
		}
	}

	json Choose(const json& a_args)
	{
		const auto text = a_args.value("text", std::string{});
		if (CleanText(text).empty())
			throw ToolError(400, "action 'choose' requires a 'text'");
		const auto name = a_args.value("name", std::string{});
		const auto list = a_args.value("list", std::string{});
		const int  index = a_args.value("index", -1);
		if (IsMessageBox(name))
			return MainThread::RunAndWait([text, list, index]() -> json {
				const auto lists = MessageBoxButtons();
				const auto match = MenuEntries::Find(lists, text, list, index);
				RE::MessageBoxMenu::SelectOption(lists[match.list].entries[match.entry].index);
				return Report(std::string(Modal::kMessageBox), lists, match);
			});
		return OnUiThread([text, name, list, index]() -> json {
			auto       found = Find(name);
			const auto match = MenuEntries::Find(found.lists, text, list, index);
			Press(found.movie.get(), found.clips[match.list], found.lists[match.list].entries[match.entry].index);
			return Report(found.menu, found.lists, match);
		});
	}
}
