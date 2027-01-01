#pragma once

#include "core/Json.h"
#include "core/ScreenBoundsLogic.h"

namespace dvb::ViewAssets
{
	/// The world camera's matrix; the view between the eyes in VR. Main thread. Throws ToolError(503) without a world camera.
	ScreenBounds::WorldToCam WorldCamera();

	/// `inspect kind='assets'`: the meshes and textures the current view draws, and how much of the picture each fills.
	/// Listener thread: it reads the scene on the main thread in short steps and works out what hides what between them.
	json Handle(const json& a_args);
}
