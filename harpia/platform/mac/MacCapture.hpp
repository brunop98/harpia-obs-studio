#pragma once

#include <functional>
#include <string>
#include <vector>

class QScreen;

namespace harpia::mac_capture {

struct Display {
	QScreen *screen;
	std::string uuid;
};

enum class MediaPermission { Camera, Microphone };
enum class PermissionStatus { Undetermined, Granted, Denied };

std::vector<Display> displays();
bool screenAccessGranted();
bool requestScreenAccess();
PermissionStatus mediaPermissionStatus(MediaPermission permission);
// Delivers the result on the main thread.
void requestMediaPermission(MediaPermission permission, std::function<void(bool)> completion);

} // namespace harpia::mac_capture
