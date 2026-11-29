#pragma once

namespace harpia {

// Whether desktop applications are allowed to use the camera, as far as the OS
// privacy settings can tell us. Used to explain an empty camera list.
enum class CameraAccess {
	Allowed,        // privacy settings permit camera access
	DeniedByPrivacy, // OS privacy blocks desktop apps from the camera
	Unknown,        // permission has yet to be requested or could not be determined
};

// Query camera privacy without prompting.
CameraAccess cameraAccessStatus();

} // namespace harpia
