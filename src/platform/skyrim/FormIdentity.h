#pragma once

#include "core/Json.h"

namespace dvb
{
	/// { formId, formType, name, editorId } of any form, or null without one.
	json IdentifyForm(const RE::TESForm* a_form);
}
