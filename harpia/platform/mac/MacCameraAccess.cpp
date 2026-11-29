#include "platform/CameraAccess.hpp"

#include "platform/mac/MacCapture.hpp"

namespace harpia {

CameraAccess cameraAccessStatus()
{
	switch (mac_capture::mediaPermissionStatus(mac_capture::MediaPermission::Camera)) {
	case mac_capture::PermissionStatus::Granted:
		return CameraAccess::Allowed;
	case mac_capture::PermissionStatus::Denied:
		return CameraAccess::DeniedByPrivacy;
	case mac_capture::PermissionStatus::Undetermined:
		break;
	}
	return CameraAccess::Unknown;
}

} // namespace harpia
