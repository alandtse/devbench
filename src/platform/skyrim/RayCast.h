#pragma once

#include "core/Json.h"

namespace dvb::RayCast
{
	/// `inspect kind='ray'`: casts Havok rays through the loaded physics world.
	json Handle(const json& a_args);
}
