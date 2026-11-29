#include "mac-sck-common.h"
#include <CoreAudioTypes/CoreAudioTypes.h>
#include <math.h>

bool is_screen_capture_available(void)
{
    if (@available(macOS 12.5, *)) {
        return true;
    } else {
        return false;
    }
}

#pragma mark - ScreenCaptureDelegate

@implementation ScreenCaptureDelegate

- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer ofType:(SCStreamOutputType)type
{
    @synchronized(self) {
        struct screen_capture *sc = self.sc;
        if (!sc || stream != sc->disp)
            return;
        if (type == SCStreamOutputTypeScreen && !sc->audio_only) {
            screen_stream_video_update(sc, sampleBuffer);
        } else if (@available(macOS 13.0, *)) {
            if (type == SCStreamOutputTypeAudio) {
                screen_stream_audio_update(sc, sampleBuffer);
            }
        }
    }
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error
{
    NSString *errorMessage;
    switch (error.code) {
        case SCStreamErrorUserStopped:
            errorMessage = @"User stopped stream.";
            break;
        case SCStreamErrorNoCaptureSource:
            errorMessage = @"The selected capture source is no longer available.";
            break;
        default:
            errorMessage = [NSString stringWithFormat:@"Stream stopped with error %ld (\"%s\")", error.code,
                                                      error.localizedDescription.UTF8String];
            break;
    }

    MACCAP_LOG(LOG_WARNING, "%s", errorMessage.UTF8String);

    obs_source_t *source = NULL;
    @synchronized(self) {
        if (self.sc && stream == self.sc->disp) {
            self.sc->capture_failed = true;
            source = obs_source_get_ref(self.sc->source);
        }
    }
    if (source) {
        obs_source_update_properties(source);
        obs_source_release(source);
    }
}

- (void)detach
{
    @synchronized(self) {
        self.sc = NULL;
    }
}

@end

void screen_capture_stop_stream(struct screen_capture *sc)
{
    [sc->capture_delegate detach];
    if (sc->stream_started && !sc->capture_failed) {
        [sc->disp stopCaptureWithCompletionHandler:^(NSError *error) {
            if (error && error.code != SCStreamErrorAttemptToStopStreamState)
                MACCAP_ERR("Failed to stop stream: %s", error.localizedDescription.UTF8String);
        }];
    }
    sc->stream_started = false;
    sc->frame_ready = false;
    [sc->disp release];
    sc->disp = nil;
    [sc->capture_delegate release];
    sc->capture_delegate = nil;
    [sc->stream_properties release];
    sc->stream_properties = nil;
    os_event_destroy(sc->stream_start_completed);
    sc->stream_start_completed = NULL;
}

void screen_capture_release_content(struct screen_capture *sc)
{
    if (!sc->shareable_content_available)
        return;

    // The content callback can still be pending even when no list was returned.
    os_sem_wait(sc->shareable_content_available);
    [sc->shareable_content release];
    sc->shareable_content = nil;
    os_sem_destroy(sc->shareable_content_available);
    sc->shareable_content_available = NULL;
}

#pragma mark - obs_properties

void screen_capture_build_content_list(struct screen_capture *sc, bool display_capture)
{
    typedef void (^shareable_content_callback)(SCShareableContent *, NSError *);
    shareable_content_callback new_content_received = ^void(SCShareableContent *shareable_content, NSError *error) {
        if (error == nil && sc->shareable_content_available != NULL) {
            sc->shareable_content = [shareable_content retain];
        } else {
#ifdef DEBUG
            MACCAP_ERR("screen_capture_properties: Failed to get shareable content with error %s\n",
                       [[error localizedFailureReason] cStringUsingEncoding:NSUTF8StringEncoding]);
#endif
            MACCAP_LOG(LOG_WARNING, "Unable to get list of available applications or windows. "
                                    "Please check if OBS has necessary screen capture permissions.");
        }
        os_sem_post(sc->shareable_content_available);
    };

    os_sem_wait(sc->shareable_content_available);
    [sc->shareable_content release];
    sc->shareable_content = nil;
    BOOL onScreenWindowsOnly = (display_capture) ? NO : !sc->show_hidden_windows;
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:onScreenWindowsOnly
                                                 completionHandler:new_content_received];
}

bool build_display_list(struct screen_capture *sc, obs_properties_t *props)
{
    os_sem_wait(sc->shareable_content_available);

    obs_property_t *display_list = obs_properties_get(props, "display_uuid");
    obs_property_list_clear(display_list);

    // Add null entry to the top of the content list, to avoid inadvertent capture of the first enumerated display
    // when opening the source's properties window
    obs_property_list_add_string(display_list, " ", NULL);

    for (SCDisplay *display in sc->shareable_content.displays) {
        NSScreen *display_screen = nil;
        for (NSScreen *screen in NSScreen.screens) {
            NSNumber *screen_num = screen.deviceDescription[@"NSScreenNumber"];
            CGDirectDisplayID screen_display_id = (CGDirectDisplayID) screen_num.intValue;
            if (screen_display_id == display.displayID) {
                display_screen = screen;
                break;
            }
        }
        if (!display_screen) {
            continue;
        }

        char dimension_buffer[4][12] = {};
        char name_buffer[256] = {};
        snprintf(dimension_buffer[0], sizeof(dimension_buffer[0]), "%u", (uint32_t) display_screen.frame.size.width);
        snprintf(dimension_buffer[1], sizeof(dimension_buffer[0]), "%u", (uint32_t) display_screen.frame.size.height);
        snprintf(dimension_buffer[2], sizeof(dimension_buffer[0]), "%d", (int32_t) display_screen.frame.origin.x);
        snprintf(dimension_buffer[3], sizeof(dimension_buffer[0]), "%d", (int32_t) display_screen.frame.origin.y);

        snprintf(name_buffer, sizeof(name_buffer), "%.200s: %.12sx%.12s @ %.12s,%.12s",
                 display_screen.localizedName.UTF8String, dimension_buffer[0], dimension_buffer[1], dimension_buffer[2],
                 dimension_buffer[3]);

        CFUUIDRef display_uuid = CGDisplayCreateUUIDFromDisplayID(display.displayID);
        CFStringRef uuid_string = CFUUIDCreateString(kCFAllocatorDefault, display_uuid);
        obs_property_list_add_string(display_list, name_buffer,
                                     CFStringGetCStringPtr(uuid_string, kCFStringEncodingUTF8));
        CFRelease(uuid_string);
        CFRelease(display_uuid);
    }

    os_sem_post(sc->shareable_content_available);
    return true;
}

bool build_window_list(struct screen_capture *sc, obs_properties_t *props)
{
    os_sem_wait(sc->shareable_content_available);

    obs_property_t *window_list = obs_properties_get(props, "window");
    obs_property_list_clear(window_list);

    // Add null entry to the top of the content list, to avoid inadvertent capture of the first enumerated window
    // when opening the source's properties window
    obs_property_list_add_int(window_list, " ", kCGNullWindowID);

    NSPredicate *filteredWindowPredicate =
        [NSPredicate predicateWithBlock:^BOOL(SCWindow *window, NSDictionary *bindings __unused) {
            NSString *app_name = window.owningApplication.applicationName;
            NSString *title = window.title;
            if (!sc->show_empty_names) {
                return (app_name.length > 0) && (title.length > 0);
            } else {
                return YES;
            }
        }];
    NSArray<SCWindow *> *filteredWindows;
    filteredWindows = [sc->shareable_content.windows filteredArrayUsingPredicate:filteredWindowPredicate];

    NSArray<SCWindow *> *sortedWindows;
    sortedWindows = [filteredWindows sortedArrayUsingComparator:^NSComparisonResult(SCWindow *window, SCWindow *other) {
        NSComparisonResult appNameCmp = [window.owningApplication.applicationName
            compare:other.owningApplication.applicationName
            options:NSCaseInsensitiveSearch];
        if (appNameCmp == NSOrderedAscending) {
            return NSOrderedAscending;
        } else if (appNameCmp == NSOrderedSame) {
            return [window.title compare:other.title options:NSCaseInsensitiveSearch];
        } else {
            return NSOrderedDescending;
        }
    }];

    for (SCWindow *window in sortedWindows) {
        NSString *app_name = window.owningApplication.applicationName;
        NSString *title = window.title;

        const char *list_text = [[NSString stringWithFormat:@"[%@] %@", app_name, title] UTF8String];
        obs_property_list_add_int(window_list, list_text, window.windowID);
    }

    os_sem_post(sc->shareable_content_available);
    return true;
}

bool build_application_list(struct screen_capture *sc, obs_properties_t *props)
{
    os_sem_wait(sc->shareable_content_available);

    obs_property_t *application_list = obs_properties_get(props, "application");
    obs_property_list_clear(application_list);

    // Add null entry to the top of the content list, to avoid inadvertent capture of the first enumerated application
    // when opening the source's properties window
    obs_property_list_add_string(application_list, " ", 0);

    NSArray<SCRunningApplication *> *filteredApplications;
    filteredApplications = [sc->shareable_content.applications
        filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(SCRunningApplication *app,
                                                                          NSDictionary *bindings __unused) {
            return app.applicationName.length > 0;
        }]];

    NSArray<SCRunningApplication *> *sortedApplications;
    sortedApplications = [filteredApplications
        sortedArrayUsingComparator:^NSComparisonResult(SCRunningApplication *app, SCRunningApplication *other) {
            return [app.applicationName compare:other.applicationName options:NSCaseInsensitiveSearch];
        }];

    for (SCRunningApplication *application in sortedApplications) {
        const char *name = [application.applicationName UTF8String];
        const char *bundle_id = [application.bundleIdentifier UTF8String];
        obs_property_list_add_string(application_list, name, bundle_id);
    }

    os_sem_post(sc->shareable_content_available);
    return true;
}

#pragma mark - audio/video

API_AVAILABLE(macos(12.5)) void screen_stream_video_update(struct screen_capture *sc, CMSampleBufferRef sample_buffer)
{
    CVImageBufferRef image_buffer = CMSampleBufferGetImageBuffer(sample_buffer);
    if (!image_buffer)
        return;

    bool frame_detail_errored = false;
    float scale_factor = 1.0f;
    CGRect window_rect = {};

    CFArrayRef attachments_array = CMSampleBufferGetSampleAttachmentsArray(sample_buffer, false);
    if (attachments_array && CFArrayGetCount(attachments_array) > 0) {
        CFDictionaryRef attachments = CFArrayGetValueAtIndex(attachments_array, 0);
        CFNumberRef value = attachments ? CFDictionaryGetValue(attachments, SCStreamFrameInfoStatus) : NULL;
        int status;
        if (value && CFNumberGetValue(value, kCFNumberIntType, &status) && status != SCFrameStatusComplete)
            return;
    }
    if (sc->capture_type == ScreenCaptureWindowStream && attachments_array != NULL &&
        CFArrayGetCount(attachments_array) > 0) {
        CFDictionaryRef attachments_dict = CFArrayGetValueAtIndex(attachments_array, 0);
        if (attachments_dict != NULL) {
            CFTypeRef frame_scale_factor = CFDictionaryGetValue(attachments_dict, SCStreamFrameInfoScaleFactor);
            if (frame_scale_factor != NULL) {
                Boolean result = CFNumberGetValue((CFNumberRef) frame_scale_factor, kCFNumberFloatType, &scale_factor);
                if (result == false) {
                    scale_factor = 1.0f;
                    frame_detail_errored = true;
                }
            }

            CFTypeRef content_rect_dict = CFDictionaryGetValue(attachments_dict, SCStreamFrameInfoContentRect);
            CFTypeRef content_scale_factor = CFDictionaryGetValue(attachments_dict, SCStreamFrameInfoContentScale);
            if ((content_rect_dict != NULL) && (content_scale_factor != NULL)) {
                CGRect content_rect = {};
                float points_to_pixels = 0.0f;

                Boolean result =
                    CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef) content_rect_dict, &content_rect);
                if (result == false) {
                    content_rect = CGRectZero;
                    frame_detail_errored = true;
                }
                result = CFNumberGetValue((CFNumberRef) content_scale_factor, kCFNumberFloatType, &points_to_pixels);
                if (result == false) {
                    points_to_pixels = 1.0f;
                    frame_detail_errored = true;
                }

                window_rect.origin = content_rect.origin;
                window_rect.size.width = content_rect.size.width / points_to_pixels * scale_factor;
                window_rect.size.height = content_rect.size.height / points_to_pixels * scale_factor;
            }
        }
    }

    IOSurfaceRef frame_surface = CVPixelBufferGetIOSurface(image_buffer);

    IOSurfaceRef prev_current = NULL;

    if (frame_surface && !pthread_mutex_lock(&sc->mutex)) {
        bool needs_to_update_properties = false;

        if (!frame_detail_errored) {
            if (sc->capture_type == ScreenCaptureWindowStream) {
                if ((sc->frame.size.width != window_rect.size.width) ||
                    (sc->frame.size.height != window_rect.size.height)) {
                    sc->frame.size.width = window_rect.size.width;
                    sc->frame.size.height = window_rect.size.height;
                    needs_to_update_properties = true;
                }
            } else {
                int width = CVPixelBufferGetWidth(image_buffer);
                int height = CVPixelBufferGetHeight(image_buffer);

                int frameWidth = (int) sc->frame.size.width;
                int frameHeight = (int) sc->frame.size.height;

                if ((frameWidth != width) || (frameHeight != height)) {
                    sc->frame.size.width = width;
                    sc->frame.size.height = height;
                    needs_to_update_properties = true;
                }
            }
        }

        if (needs_to_update_properties) {
            [sc->stream_properties setWidth:(size_t) sc->frame.size.width];
            [sc->stream_properties setHeight:(size_t) sc->frame.size.height];

            [sc->disp updateConfiguration:sc->stream_properties completionHandler:^(NSError *_Nullable error) {
                if (error) {
                    MACCAP_ERR("screen_stream_video_update: Failed to update stream properties with error %s\n",
                               [[error localizedFailureReason] cStringUsingEncoding:NSUTF8StringEncoding]);
                }
            }];
        }

        prev_current = sc->current;
        sc->current = frame_surface;
        CFRetain(sc->current);
        IOSurfaceIncrementUseCount(sc->current);

        pthread_mutex_unlock(&sc->mutex);
    }

    if (prev_current) {
        IOSurfaceDecrementUseCount(prev_current);
        CFRelease(prev_current);
    }
}

void screen_stream_audio_update(struct screen_capture *sc, CMSampleBufferRef sample_buffer)
{
    CMFormatDescriptionRef format_description = CMSampleBufferGetFormatDescription(sample_buffer);
    if (!format_description)
        return;
    const AudioStreamBasicDescription *audio_description =
        CMAudioFormatDescriptionGetStreamBasicDescription(format_description);
    if (!audio_description || audio_description->mFormatID != kAudioFormatLinearPCM ||
        !(audio_description->mFormatFlags & kAudioFormatFlagIsFloat) || audio_description->mBitsPerChannel != 32 ||
        audio_description->mChannelsPerFrame == 0 || audio_description->mChannelsPerFrame > 2 ||
        audio_description->mSampleRate <= 0)
        return;

    const CMItemCount frames = CMSampleBufferGetNumSamples(sample_buffer);
    const double timestamp = CMTimeGetSeconds(CMSampleBufferGetOutputPresentationTimeStamp(sample_buffer));
    if (frames <= 0 || frames > (CMItemCount) UINT32_MAX || !isfinite(timestamp) || timestamp < 0)
        return;

    // ScreenCaptureKit is configured for mono/stereo. CoreMedia owns the
    // buffers until the retained block is released after OBS copies them.
    struct {
        AudioBufferList list;
        AudioBuffer second;
    } audio_buffers = {};
    CMBlockBufferRef block = NULL;
    const OSStatus status = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sample_buffer, NULL, &audio_buffers.list, sizeof(audio_buffers), NULL, NULL, 0, &block);
    const bool planar = (audio_description->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
    const bool stereo = audio_description->mChannelsPerFrame == 2;
    const bool second_buffer = planar && stereo;
    const size_t bytes_per_buffer = (size_t) frames * (stereo && !planar ? 2 : 1) * sizeof(float);
    if (status == noErr && audio_buffers.list.mNumberBuffers == (second_buffer ? 2U : 1U) &&
        audio_buffers.list.mBuffers[0].mData && audio_buffers.list.mBuffers[0].mDataByteSize >= bytes_per_buffer &&
        (!second_buffer || (audio_buffers.second.mData && audio_buffers.second.mDataByteSize >= bytes_per_buffer))) {
        struct obs_source_audio audio_data = {};
        audio_data.data[0] = audio_buffers.list.mBuffers[0].mData;
        if (second_buffer)
            audio_data.data[1] = audio_buffers.second.mData;
        audio_data.frames = (uint32_t) frames;
        audio_data.speakers = stereo ? SPEAKERS_STEREO : SPEAKERS_MONO;
        audio_data.samples_per_sec = (uint32_t) audio_description->mSampleRate;
        audio_data.timestamp = (uint64_t) (timestamp * NSEC_PER_SEC);
        audio_data.format = planar ? AUDIO_FORMAT_FLOAT_PLANAR : AUDIO_FORMAT_FLOAT;
        obs_source_output_audio(sc->source, &audio_data);
    }
    if (block)
        CFRelease(block);
}
