#pragma once

#include "core/Json.h"

namespace dvb::MenuEntries
{
	/// `menu action='choose'`: press the entry with the given text.
	json Choose(const json& a_args);
}
