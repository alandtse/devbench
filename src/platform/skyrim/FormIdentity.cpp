#include "FormIdentity.h"

#include "core/GameText.h"

#include <format>

namespace dvb
{
	json IdentifyForm(const RE::TESForm* a_form)
	{
		if (!a_form)
			return nullptr;
		json j{
			{ "formId", std::format("0x{:08X}", a_form->GetFormID()) },
			{ "formType", std::string(RE::FormTypeToString(a_form->GetFormType())) },
		};
		if (const char* n = a_form->GetName(); n && *n)
			j["name"] = FromGame(n);
		if (const char* e = a_form->GetFormEditorID(); e && *e)
			j["editorId"] = e;
		return j;
	}
}
