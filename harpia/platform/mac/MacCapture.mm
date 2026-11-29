#include "platform/mac/MacCapture.hpp"

#include <QGuiApplication>
#include <QScreen>
#include <QtGui/qscreen_platform.h>

#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#include <dispatch/dispatch.h>

namespace harpia::mac_capture {

std::vector<Display> displays()
{
	std::vector<Display> result;
	for (QScreen *screen : QGuiApplication::screens()) {
		const auto *interface = screen->nativeInterface<QNativeInterface::QCocoaScreen>();
		if (!interface)
			continue;
		NSScreen *nativeScreen = interface->nativeScreen();
		NSNumber *number = nativeScreen.deviceDescription[@"NSScreenNumber"];
		const CGDirectDisplayID id = number.unsignedIntValue;
		if (!id)
			continue;
		CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(id);
		if (!uuid)
			continue;
		NSString *identifier = CFBridgingRelease(CFUUIDCreateString(kCFAllocatorDefault, uuid));
		CFRelease(uuid);
		if (identifier.length)
			result.push_back({screen, identifier.UTF8String});
	}
	return result;
}

bool screenAccessGranted()
{
	return CGPreflightScreenCaptureAccess();
}

bool requestScreenAccess()
{
	return screenAccessGranted() || CGRequestScreenCaptureAccess();
}

static AVMediaType mediaType(MediaPermission permission)
{
	return permission == MediaPermission::Camera ? AVMediaTypeVideo : AVMediaTypeAudio;
}

PermissionStatus mediaPermissionStatus(MediaPermission permission)
{
	switch ([AVCaptureDevice authorizationStatusForMediaType:mediaType(permission)]) {
	case AVAuthorizationStatusAuthorized:
		return PermissionStatus::Granted;
	case AVAuthorizationStatusNotDetermined:
		return PermissionStatus::Undetermined;
	case AVAuthorizationStatusDenied:
	case AVAuthorizationStatusRestricted:
		return PermissionStatus::Denied;
	}
	return PermissionStatus::Denied;
}

void requestMediaPermission(MediaPermission permission, std::function<void(bool)> completion)
{
	[AVCaptureDevice requestAccessForMediaType:mediaType(permission) completionHandler:^(BOOL granted) {
		dispatch_async(dispatch_get_main_queue(), ^{
			completion(granted);
		});
	}];
}

} // namespace harpia::mac_capture
