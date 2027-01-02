#include "MenuEntries.h"
#include "GameEvents.h"
#include "RemovedClipGuard.h"

#include "core/GameText.h"
#include "core/GfxLogic.h"
#include "core/MainThread.h"
#include "core/MenuEntriesLogic.h"
#include "core/ModalLogic.h"
#include "core/ProbeLogic.h"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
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

		RE::GFxValue Parent(const RE::GFxValue& a_clip) { return Member(a_clip, "_parent"); }

		// A clip is on screen only when every clip around it is.
		bool IsVisible(const RE::GFxValue& a_clip)
		{
			RE::GFxValue clip = a_clip;
			for (int i = 0; i < kMaxParents && clip.IsDisplayObject(); ++i) {
				RE::GFxValue::DisplayInfo info;
				if (clip.GetDisplayInfo(&info) && (!info.GetVisible() || info.GetAlpha() <= 0.0))
					return false;
				const auto parent = Parent(clip);
				clip = parent;  // a copy: GFxValue's move assignment leaks the old value
			}
			return true;
		}

		// Menus that drop presses for a moment tell so above the list, and the press itself does not fail.
		bool MenuTakesPresses(const RE::GFxValue& a_list)
		{
			RE::GFxValue clip = a_list;
			for (int i = 0; i < kMaxParents && clip.IsDisplayObject(); ++i) {
				// The dialogue menu, at the start of every line.
				if (const auto allow = Member(clip, "bAllowProgress"); allow.IsBool())
					return allow.GetBool();
				// The game's item menus, while a panel slides: only 1 (categories) and 2 (categories and items) take presses.
				if (const auto state = Member(clip, "iCurrentState"); state.IsNumber() && clip.HasMember("_CategoriesList"))
					return state.GetNumber() == 1.0 || state.GetNumber() == 2.0;
				const auto parent = Parent(clip);
				clip = parent;  // a copy, as in IsVisible
			}
			return true;
		}

		bool IsDisabled(const RE::GFxValue& a_list)
		{
			return std::ranges::any_of(std::array{ "bDisableInput", "disableInput", "bDisableSelection", "disableSelection" },
				[&](const char* a_flag) { return IsTrue(Member(a_list, a_flag)); });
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
				return !m_vanilla.IsObject() || !m_vanilla.Invoke("EntryMatchesFunc", &matches, &a_entry, 1) || !matches.IsBool() || matches.GetBool();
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
			                     !IsDisabled(a_clip.value) && MenuTakesPresses(a_clip.value);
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

		// The named menu, or the topmost open one that has a list. The player cannot reach what is below a modal or pausing menu.
		Found Find(const std::string& a_name)
		{
			auto* ui = RE::UI::GetSingleton();
			if (!ui)
				throw ToolError(409, "UI not ready");
			const auto  named = a_name.empty() ? nullptr : ui->GetMenu(a_name);
			Found       out;
			std::string above;
			for (auto i = ui->menuStack.size(); i-- > 0;) {
				const auto& menu = ui->menuStack[i];
				if (!menu || !menu->uiMovie)
					continue;
				const auto item = std::ranges::find_if(ui->menuMap, [&](const auto& a_item) { return a_item.second.menu == menu; });
				if (item == ui->menuMap.end())
					continue;
				const std::string name = item->first.c_str();
				if (menu == named && !above.empty())
					throw ToolError(409, std::format("{} is behind {}", name, above));
				const bool benign = Modal::IsBenign(name);
				if (a_name.empty() ? !benign : menu == named) {
					out.menu = name;
					out.movie = menu->uiMovie;
					FindLists(menu->uiMovie.get(), out);
					if (named || !out.lists.empty())
						return out;
				}
				if (above.empty() && !benign && (menu->Modal() || menu->PausesGame())) {
					if (a_name.empty())
						return out;
					above = name;
				}
			}
			if (!a_name.empty())
				throw ToolError(404, "menu not open: " + a_name);
			out.menu.clear();
			return out;
		}

		// The handlers of a selection can rebuild the list, so the text is compared too.
		bool IsSelected(const RE::GFxValue& a_list, const Entry& a_entry)
		{
			List now;
			return ReadList({ a_list, {} }, now) && now.selected == a_entry.index &&
			       std::ranges::any_of(now.entries, [&](const Entry& a_now) { return a_now.index == a_entry.index && a_now.text == a_entry.text; });
		}

		// What an arrow key does to such a list, straight to the row.
		void Highlight(RE::GFxMovieView* a_movie, RE::GFxValue& a_list, const Entry& a_entry)
		{
			const RE::GFxValue index(static_cast<double>(a_entry.index));
			a_list.SetMember("selectedIndex", index);
			a_list.Invoke("UpdateList");
			a_list.Invoke("UpdateList");  // the first one rounds the slider's value to the step of the slider shown before
			if (!IsSelected(a_list, a_entry))
				throw ToolError(409, "the list did not accept the selection");
			RE::GFxValue event;
			RE::GFxValue entry;
			a_movie->CreateObject(&event);
			Member(a_list, "entryList").GetElement(static_cast<std::uint32_t>(a_entry.index), &entry);
			event.SetMember("type", RE::GFxValue("listMovedDown"));
			event.SetMember("index", index);
			event.SetMember("entry", entry);
			if (!a_list.Invoke("dispatchEvent", nullptr, &event, 1))
				throw ToolError(422, "the entry was selected but the menu was not told");
		}

		void Press(RE::GFxMovieView* a_movie, RE::GFxValue& a_list, const Entry& a_entry)
		{
			if (FollowsHighlight(a_list))
				return Highlight(a_movie, a_list, a_entry);
			// A list that scrolls selects the row under the pointer, unless the last move came from the keyboard.
			for (const char* mouse : { "bMouseDrivenNav", "isMouseDrivenNav" })
				if (a_list.HasMember(mouse))
					a_list.SetMember(mouse, RE::GFxValue(false));
			// Menus ignore a "mouse" press (0) on an entry that is not under the pointer.
			const RE::GFxValue keyboard(1.0);
			const RE::GFxValue args[]{ RE::GFxValue(static_cast<double>(a_entry.index)), keyboard };
			a_list.Invoke("doSetSelectedIndex", nullptr, args, 2);
			if (!IsSelected(a_list, a_entry))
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

		// -1 when the caller gave none.
		int IndexArgument(const json& a_args)
		{
			try {
				return static_cast<int>(ProbeLogic::ParseIntegerArgument(a_args, "index", -1, 0, std::numeric_limits<int>::max()));
			} catch (const std::invalid_argument& e) {
				throw ToolError(400, e.what());
			}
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
		const int  index = IndexArgument(a_args);
		if (IsMessageBox(name))
			return MainThread::RunAndWait([text, list, index]() -> json {
				const auto lists = MessageBoxButtons();
				const auto match = MenuEntries::Find(lists, text, list, index);
				RE::MessageBoxMenu::SelectOption(lists[match.list].entries[match.entry].index);
				return Report(std::string(Modal::kMessageBox), lists, match);
			});
		return OnUiThread([text, name, list, index]() -> json {
			const RemovedClipGuard::Scope guard;  // the scan reads every variable, also one whose clip a frame change removed

			auto       found = Find(name);
			const auto match = MenuEntries::Find(found.lists, text, list, index);
			Press(found.movie.get(), found.clips[match.list], found.lists[match.list].entries[match.entry]);
			return Report(found.menu, found.lists, match);
		});
	}
}
