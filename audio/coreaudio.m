/*
 * QEMU OS X CoreAudio audio driver
 *
 * Copyright (c) 2005 Mike Kronenberg
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include <CoreAudio/CoreAudio.h>
#include <AudioToolbox/AudioConverter.h>
#include <math.h>
#include <pthread.h>            /* pthread_X */

#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/error-report.h"
#include "qemu/audio.h"
#include "qom/object.h"
#include "audio_int.h"

#define TYPE_AUDIO_COREAUDIO "audio-coreaudio"
OBJECT_DECLARE_SIMPLE_TYPE(AudioCoreaudio, AUDIO_COREAUDIO)

struct AudioCoreaudio {
    AudioMixengBackend parent_obj;
};

typedef struct coreaudioVoiceOut {
    HWVoiceOut hw;
    pthread_mutex_t buf_mutex;
    AudioDeviceID device_id;
    int frame_size_setting;
    uint32_t buffer_count;
    size_t period_frames;       /* frames of the voice in a device buffer */
    AudioDeviceIOProcID ioprocid;
    bool enabled;
    QEMUBH *drained_bh;

    /* protected by buf_mutex */
    bool primed;                /* playing, see coreaudio_out_frames() */
    size_t queued_frames;       /* while not primed: frames seen in the ring */
    size_t quiet_frames;        /* and for how long there were as many */
    bool draining;              /* disabled, but the ring is played out */
    AudioStreamBasicDescription device_format;
    /* only for a device that does not have the format of the voice */
    AudioConverterRef converter;
    float *convert_buf;         /* period_frames */
} CoreaudioVoiceOut;

static const AudioObjectPropertyAddress voice_out_addr = {
    kAudioHardwarePropertyDefaultOutputDevice,
    kAudioObjectPropertyScopeGlobal,
    kAudioObjectPropertyElementMain
};

static const AudioObjectPropertyAddress stream_format_addr = {
    kAudioDevicePropertyStreamFormat,
    kAudioDevicePropertyScopeOutput,
    kAudioObjectPropertyElementMain
};

static OSStatus coreaudio_get_voice_out(AudioDeviceID *id)
{
    UInt32 size = sizeof(*id);

    return AudioObjectGetPropertyData(kAudioObjectSystemObject,
                                      &voice_out_addr,
                                      0,
                                      NULL,
                                      &size,
                                      id);
}

static OSStatus coreaudio_get_out_framesizerange(AudioDeviceID id,
                                                 AudioValueRange *framerange)
{
    UInt32 size = sizeof(*framerange);
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyBufferFrameSizeRange,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };

    return AudioObjectGetPropertyData(id,
                                      &addr,
                                      0,
                                      NULL,
                                      &size,
                                      framerange);
}

static OSStatus coreaudio_get_out_framesize(AudioDeviceID id, UInt32 *framesize)
{
    UInt32 size = sizeof(*framesize);
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyBufferFrameSize,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };

    return AudioObjectGetPropertyData(id,
                                      &addr,
                                      0,
                                      NULL,
                                      &size,
                                      framesize);
}

static OSStatus coreaudio_set_out_framesize(AudioDeviceID id, UInt32 *framesize)
{
    UInt32 size = sizeof(*framesize);
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyBufferFrameSize,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };

    return AudioObjectSetPropertyData(id,
                                      &addr,
                                      0,
                                      NULL,
                                      size,
                                      framesize);
}

static OSStatus coreaudio_get_out_streamformat(AudioDeviceID id,
                                               AudioStreamBasicDescription *d)
{
    UInt32 size = sizeof(*d);

    return AudioObjectGetPropertyData(id,
                                      &stream_format_addr,
                                      0,
                                      NULL,
                                      &size,
                                      d);
}

static OSStatus coreaudio_set_out_streamformat(AudioDeviceID id,
                                               AudioStreamBasicDescription *d)
{
    UInt32 size = sizeof(*d);
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyStreamFormat,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };

    return AudioObjectSetPropertyData(id,
                                      &addr,
                                      0,
                                      NULL,
                                      size,
                                      d);
}

static OSStatus coreaudio_get_out_isrunning(AudioDeviceID id, UInt32 *result)
{
    UInt32 size = sizeof(*result);
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyDeviceIsRunning,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };

    return AudioObjectGetPropertyData(id,
                                      &addr,
                                      0,
                                      NULL,
                                      &size,
                                      result);
}

static void coreaudio_logstatus(OSStatus status)
{
    const char *str = "BUG";

    switch (status) {
    case kAudioHardwareNoError:
        str = "kAudioHardwareNoError";
        break;

    case kAudioHardwareNotRunningError:
        str = "kAudioHardwareNotRunningError";
        break;

    case kAudioHardwareUnspecifiedError:
        str = "kAudioHardwareUnspecifiedError";
        break;

    case kAudioHardwareUnknownPropertyError:
        str = "kAudioHardwareUnknownPropertyError";
        break;

    case kAudioHardwareBadPropertySizeError:
        str = "kAudioHardwareBadPropertySizeError";
        break;

    case kAudioHardwareIllegalOperationError:
        str = "kAudioHardwareIllegalOperationError";
        break;

    case kAudioHardwareBadDeviceError:
        str = "kAudioHardwareBadDeviceError";
        break;

    case kAudioHardwareBadStreamError:
        str = "kAudioHardwareBadStreamError";
        break;

    case kAudioHardwareUnsupportedOperationError:
        str = "kAudioHardwareUnsupportedOperationError";
        break;

    case kAudioDeviceUnsupportedFormatError:
        str = "kAudioDeviceUnsupportedFormatError";
        break;

    case kAudioDevicePermissionsError:
        str = "kAudioDevicePermissionsError";
        break;

    default:
        error_printf(" Reason: status code %" PRId32, (int32_t)status);
        return;
    }

    error_printf(" Reason: %s", str);
}

static void G_GNUC_PRINTF(2, 3) coreaudio_logerr(OSStatus status,
                                                const char *fmt, ...)
{
    va_list ap;

    error_printf("coreaudio: ");
    va_start(ap, fmt);
    error_vprintf(fmt, ap);
    va_end(ap);
    coreaudio_logstatus(status);
    error_printf("\n");
}

static void G_GNUC_PRINTF(3, 4) coreaudio_logerr2(OSStatus status,
                                                  const char *typ,
                                                  const char *fmt, ...)
{
    va_list ap;

    error_printf("coreaudio: Could not initialize %s: ", typ);
    va_start(ap, fmt);
    error_vprintf(fmt, ap);
    va_end(ap);
    coreaudio_logstatus(status);
    error_printf("\n");
}

#define coreaudio_playback_logerr(status, ...) \
    coreaudio_logerr2(status, "playback", __VA_ARGS__)

static int coreaudio_voice_out_buf_lock(CoreaudioVoiceOut *core,
                                        const char *fn_name)
{
    int err;

    err = pthread_mutex_lock(&core->buf_mutex);
    if (err) {
        error_report("coreaudio: Could not lock voice for %s: %s",
                     fn_name, strerror(err));
        return -1;
    }
    return 0;
}

static int coreaudio_voice_out_buf_unlock(CoreaudioVoiceOut *core,
                                          const char *fn_name)
{
    int err;

    err = pthread_mutex_unlock(&core->buf_mutex);
    if (err) {
        error_report("coreaudio: Could not unlock voice for %s: %s",
                     fn_name, strerror(err));
        return -1;
    }
    return 0;
}

#define COREAUDIO_WRAPPER_FUNC(name, ret_type, args_decl, args)       \
    static ret_type glue(coreaudio_, name)args_decl                   \
    {                                                                 \
        CoreaudioVoiceOut *core = (CoreaudioVoiceOut *)hw;            \
        ret_type ret;                                                 \
                                                                      \
        if (coreaudio_voice_out_buf_lock(core, "coreaudio_" #name)) { \
            return 0;                                                 \
        }                                                             \
                                                                      \
        ret = glue(audio_generic_, name)args;                         \
                                                                      \
        coreaudio_voice_out_buf_unlock(core, "coreaudio_" #name);     \
        return ret;                                                   \
    }
COREAUDIO_WRAPPER_FUNC(buffer_get_free, size_t, (HWVoiceOut *hw), (hw))
COREAUDIO_WRAPPER_FUNC(get_buffer_out, void *, (HWVoiceOut *hw, size_t *size),
                       (hw, size))
COREAUDIO_WRAPPER_FUNC(put_buffer_out, size_t,
                       (HWVoiceOut *hw, void *buf, size_t size),
                       (hw, buf, size))
COREAUDIO_WRAPPER_FUNC(write, size_t, (HWVoiceOut *hw, void *buf, size_t size),
                       (hw, buf, size))
#undef COREAUDIO_WRAPPER_FUNC

static void coreaudio_out_unprime(CoreaudioVoiceOut *core)
{
    core->primed = false;
    core->queued_frames = 0;
    core->quiet_frames = 0;
}

/*
 * Jitter buffer: how many of the queued frames to play in this period.
 *
 * Playing starts once half of the ring is queued (but at least one period),
 * also after an underrun. Without the cushion, playback runs with about one
 * buffer queued, and every late audio timer (the main loop also runs the vCPUs'
 * I/O and virgl) costs a whole buffer of silence.
 *
 * A sound can be shorter than the cushion. It is played when the ring has
 * not grown for as long as the cushion lasts, or when the voice is disabled.
 * The last frames of a sound do not fill a period; they are played, too,
 * and not left for the next sound.
 */
static size_t coreaudio_out_frames(CoreaudioVoiceOut *core)
{
    HWVoiceOut *hw = &core->hw;
    size_t pending = hw->pending_emul / hw->info.bytes_per_frame;
    size_t cushion = MAX(hw->samples / 2, core->period_frames);

    if (!core->primed) {
        if (pending != core->queued_frames) {
            core->queued_frames = pending;
            core->quiet_frames = 0;
        } else {
            core->quiet_frames += core->period_frames;
        }
        if (!pending || (pending < cushion && core->quiet_frames < cushion &&
                         !core->draining)) {
            return 0;
        }
        core->primed = true;
    }

    if (pending < core->period_frames) {
        coreaudio_out_unprime(core);
        return pending;
    }
    return core->period_frames;
}

/* Move frames of the voice from the ring to a buffer, with buf_mutex held */
static void coreaudio_out_copy(CoreaudioVoiceOut *core, void *out,
                               size_t frames)
{
    HWVoiceOut *hw = &core->hw;
    size_t len = frames * hw->info.bytes_per_frame;

    while (len) {
        size_t write_len, start;

        start = audio_ring_posb(hw->pos_emul, hw->pending_emul, hw->size_emul);
        assert(start < hw->size_emul);

        write_len = MIN(MIN(hw->pending_emul, len),
                        hw->size_emul - start);

        memcpy(out, hw->buf_emul + start, write_len);
        hw->pending_emul -= write_len;
        len -= write_len;
        out += write_len;
    }
}

/* The converter wants more frames of the voice. Called with buf_mutex held. */
static OSStatus coreaudio_out_convert_input(
    AudioConverterRef converter,
    UInt32 *frames,
    AudioBufferList *data,
    AudioStreamPacketDescription **descriptions,
    void *opaque)
{
    CoreaudioVoiceOut *core = opaque;
    struct audio_pcm_info *info = &core->hw.info;
    size_t n = MIN(core->hw.pending_emul / info->bytes_per_frame,
                   core->period_frames);
    int channels = info->nchannels;

    n = MIN(n, *frames);
    *frames = n;
    if (!n) {
        /* Without an error this would be the end of everything */
        return kAudioHardwareUnspecifiedError;
    }
    coreaudio_out_copy(core, core->convert_buf, n);
    if (core->device_format.mChannelsPerFrame == 1 && channels > 1) {
        /* The converter would only take the first channel */
        for (size_t i = 0; i < n; i++) {
            float sum = 0;

            for (int j = 0; j < channels; j++) {
                sum += core->convert_buf[i * channels + j];
            }
            core->convert_buf[i] = sum / channels;
        }
        channels = 1;
    }
    data->mBuffers[0].mNumberChannels = channels;
    data->mBuffers[0].mData = core->convert_buf;
    data->mBuffers[0].mDataByteSize = n * channels * sizeof(float);
    return kAudioHardwareNoError;
}

static void coreaudio_out_convert(CoreaudioVoiceOut *core,
                                  const AudioBuffer *out)
{
    AudioBufferList list = { .mNumberBuffers = 1, .mBuffers[0] = *out };
    UInt32 frames = out->mDataByteSize / core->device_format.mBytesPerFrame;

    /* This fills less than the buffer if there is not enough in the ring */
    AudioConverterFillComplexBuffer(core->converter,
                                    coreaudio_out_convert_input, core, &frames,
                                    &list, NULL);
}

/*
 * callback to feed audiooutput buffer. called without BQL.
 * allowed to lock "buf_mutex", but disallowed to have any other locks.
 */
static OSStatus out_device_ioproc(
    AudioDeviceID inDevice,
    const AudioTimeStamp *inNow,
    const AudioBufferList *inInputData,
    const AudioTimeStamp *inInputTime,
    AudioBufferList *outOutputData,
    const AudioTimeStamp *inOutputTime,
    void *hwptr)
{
    const AudioBuffer *buffer = &outOutputData->mBuffers[0];
    HWVoiceOut *hw = hwptr;
    CoreaudioVoiceOut *core = hwptr;
    size_t frames;

    if (coreaudio_voice_out_buf_lock(core, "out_device_ioproc")) {
        inInputTime = 0;
        return 0;
    }

    if (inDevice != core->device_id) {
        coreaudio_voice_out_buf_unlock(core, "out_device_ioproc(old device)");
        return 0;
    }

    /* Core Audio passes a buffer of silence, so what is not written is that */
    frames = coreaudio_out_frames(core);
    if (!frames && core->draining) {
        /* The device cannot be stopped from here, see init_out_device() */
        qemu_bh_schedule(core->drained_bh);
    }
    if (!core->converter) {
        /* The format of the device can change before this voice knows of it */
        frames = MIN(frames, buffer->mDataByteSize / hw->info.bytes_per_frame);
        coreaudio_out_copy(core, buffer->mData, frames);
    } else if (frames) {
        coreaudio_out_convert(core, buffer);
    }
    if (core->converter && !core->primed) {
        /* Nothing of a sound that has ended is for the next one */
        AudioConverterReset(core->converter);
    }

    coreaudio_voice_out_buf_unlock(core, "out_device_ioproc");
    return 0;
}

static void coreaudio_free_converter(CoreaudioVoiceOut *core)
{
    if (core->converter) {
        AudioConverterDispose(core->converter);
        core->converter = NULL;
    }
    g_clear_pointer(&core->convert_buf, g_free);
}

static bool coreaudio_same_format(const AudioStreamBasicDescription *a,
                                  const AudioStreamBasicDescription *b)
{
    return a->mSampleRate == b->mSampleRate &&
           a->mChannelsPerFrame == b->mChannelsPerFrame &&
           a->mBytesPerFrame == b->mBytesPerFrame &&
           !((a->mFormatFlags ^ b->mFormatFlags) & kAudioFormatFlagIsFloat);
}

/*
 * Play in the format that the device has. It can have a single one, as a
 * Bluetooth headset does while its microphone is in use: one channel of 16 kHz.
 */
static OSStatus coreaudio_init_converter(CoreaudioVoiceOut *core,
                                         AudioDeviceID id,
                                         AudioStreamBasicDescription voice)
{
    AudioStreamBasicDescription *device = &core->device_format;
    UInt32 prime = kConverterPrimeMethod_None;
    OSStatus status;

    status = coreaudio_get_out_streamformat(id, device);
    if (status != kAudioHardwareNoError ||
        coreaudio_same_format(device, &voice)) {
        return status;
    }
    if (device->mFormatID != kAudioFormatLinearPCM || !device->mBytesPerFrame ||
        (device->mFormatFlags & kAudioFormatFlagIsNonInterleaved) ||
        device->mSampleRate <= 0) {
        return kAudioDeviceUnsupportedFormatError;
    }

    voice.mFormatFlags |= kAudioFormatFlagIsPacked;
    if (device->mChannelsPerFrame == 1) {
        voice.mChannelsPerFrame = 1;
        voice.mBytesPerFrame = voice.mBytesPerPacket = sizeof(float);
    }
    status = AudioConverterNew(&voice, device, &core->converter);
    if (status != kAudioHardwareNoError) {
        core->converter = NULL;
        return status;
    }
    /* It could not get frames of the future, and does not need them */
    AudioConverterSetProperty(core->converter, kAudioConverterPrimeMethod,
                              sizeof(prime), &prime);
    return kAudioHardwareNoError;
}

static OSStatus handle_out_format_change(
    AudioObjectID in_object_id,
    UInt32 in_number_addresses,
    const AudioObjectPropertyAddress *in_addresses,
    void *in_client_data);

/* With set_format the device is to take the format of the voice if it can */
static OSStatus coreaudio_init_frame_size(CoreaudioVoiceOut *core,
                                          AudioDeviceID device_id)
{
    AudioValueRange value_range;
    OSStatus status;
    UInt32 device_frame_size;
    double frame_size;

    /* get minimum and maximum buffer frame sizes */
    status = coreaudio_get_out_framesizerange(device_id, &value_range);
    if (status == kAudioHardwareBadObjectError) {
        return status;
    }
    if (status != kAudioHardwareNoError) {
        coreaudio_playback_logerr(status,
                                  "Could not get device buffer frame range");
        return status;
    }

    /* As long as the setting says, in the rate of the device */
    frame_size = ceil(core->frame_size_setting *
                      core->device_format.mSampleRate / core->hw.info.freq);
    if (value_range.mMinimum > frame_size) {
        device_frame_size = value_range.mMinimum;
        warn_report("coreaudio: Upsizing buffer frames to %f",
                    value_range.mMinimum);
    } else if (value_range.mMaximum < frame_size) {
        device_frame_size = value_range.mMaximum;
        warn_report("coreaudio: Downsizing buffer frames to %f",
                    value_range.mMaximum);
    } else {
        device_frame_size = frame_size;
    }

    /* set Buffer Frame Size */
    status = coreaudio_set_out_framesize(device_id, &device_frame_size);
    if (status == kAudioHardwareBadObjectError) {
        return status;
    }
    if (status != kAudioHardwareNoError) {
        coreaudio_playback_logerr(status,
                                  "Could not set device buffer frame size %" PRIu32,
                                  (uint32_t)device_frame_size);
        return status;
    }

    /* get Buffer Frame Size */
    status = coreaudio_get_out_framesize(device_id, &device_frame_size);
    if (status == kAudioHardwareBadObjectError) {
        return status;
    }
    if (status != kAudioHardwareNoError) {
        coreaudio_playback_logerr(status,
                                  "Could not get device buffer frame size");
        return status;
    }

    core->period_frames = ceil((double)device_frame_size * core->hw.info.freq /
                               core->device_format.mSampleRate);
    if (core->converter) {
        core->convert_buf = g_malloc(core->period_frames *
                                     core->hw.info.bytes_per_frame);
    }
    return kAudioHardwareNoError;
}

static OSStatus init_out_device(CoreaudioVoiceOut *core, bool set_format)
{
    AudioDeviceID device_id;
    AudioDeviceIOProcID ioprocid;
    OSStatus status;

    AudioStreamBasicDescription stream_basic_description = {
        .mBitsPerChannel = audio_format_bits(core->hw.info.af),
        .mBytesPerFrame = core->hw.info.bytes_per_frame,
        .mBytesPerPacket = core->hw.info.bytes_per_frame,
        .mChannelsPerFrame = core->hw.info.nchannels,
        .mFormatFlags = kLinearPCMFormatFlagIsFloat,
        .mFormatID = kAudioFormatLinearPCM,
        .mFramesPerPacket = 1,
        .mSampleRate = core->hw.info.freq
    };

    status = coreaudio_get_voice_out(&device_id);
    if (status != kAudioHardwareNoError) {
        coreaudio_playback_logerr(status,
                                  "Could not get default output device");
        return status;
    }
    if (device_id == kAudioDeviceUnknown) {
        error_report("coreaudio: Could not initialize playback: "
                     "Unknown audio device");
        return status;
    }

    /* set Samplerate */
    core->device_format = stream_basic_description;
    status = kAudioDeviceUnsupportedFormatError;
    if (set_format) {
        status = coreaudio_set_out_streamformat(device_id,
                                                &stream_basic_description);
        if (status == kAudioHardwareBadObjectError) {
            return 0;
        }
    }
    if (status != kAudioHardwareNoError) {
        status = coreaudio_init_converter(core, device_id,
                                          stream_basic_description);
        if (status == kAudioHardwareBadObjectError) {
            return 0;
        }
    }
    if (status != kAudioHardwareNoError) {
        coreaudio_playback_logerr(status,
                                  "Could not set samplerate %lf",
                                  stream_basic_description.mSampleRate);
        return status;
    }

    status = coreaudio_init_frame_size(core, device_id);
    if (status != kAudioHardwareNoError) {
        coreaudio_free_converter(core);
        return status == kAudioHardwareBadObjectError ? 0 : status;
    }

    /*
     * set Callback.
     *
     * On macOS 11.3.1, Core Audio calls AudioDeviceIOProc after calling an
     * internal function named HALB_Mutex::Lock(), which locks a mutex in
     * HALB_IOThread::Entry(void*). HALB_Mutex::Lock() is also called in
     * AudioObjectGetPropertyData, which is called by coreaudio driver.
     * Therefore, the specified callback must be designed to avoid a deadlock
     * with the callers of AudioObjectGetPropertyData.
     */
    ioprocid = NULL;
    status = AudioDeviceCreateIOProcID(device_id,
                                       out_device_ioproc,
                                       &core->hw,
                                       &ioprocid);
    if (status == kAudioHardwareBadDeviceError) {
        coreaudio_free_converter(core);
        return 0;
    }
    if (status != kAudioHardwareNoError || ioprocid == NULL) {
        coreaudio_playback_logerr(status, "Could not set IOProc");
        coreaudio_free_converter(core);
        return status;
    }

    core->device_id = device_id;
    core->hw.samples = core->buffer_count * core->period_frames;
    audio_generic_initialize_buffer_out(&core->hw);
    coreaudio_out_unprime(core);
    core->draining = false;
    core->ioprocid = ioprocid;

    status = AudioObjectAddPropertyListener(device_id, &stream_format_addr,
                                            handle_out_format_change, core);
    if (status != kAudioHardwareNoError) {
        coreaudio_playback_logerr(status,
                                  "Could not listen to format changes");
    }
    return 0;
}

static void fini_out_device(CoreaudioVoiceOut *core)
{
    OSStatus status;
    UInt32 isrunning;

    /* This fails if the device is gone, and there is nothing to remove then */
    AudioObjectRemovePropertyListener(core->device_id, &stream_format_addr,
                                      handle_out_format_change, core);

    /* stop playback */
    status = coreaudio_get_out_isrunning(core->device_id, &isrunning);
    if (status != kAudioHardwareBadObjectError) {
        if (status != kAudioHardwareNoError) {
            coreaudio_logerr(status,
                             "Could not determine whether device is playing");
        }

        if (isrunning) {
            status = AudioDeviceStop(core->device_id, core->ioprocid);
            if (status != kAudioHardwareBadDeviceError && status != kAudioHardwareNoError) {
                coreaudio_logerr(status, "Could not stop playback");
            }
        }
    }

    /* remove callback */
    status = AudioDeviceDestroyIOProcID(core->device_id,
                                        core->ioprocid);
    if (status != kAudioHardwareBadDeviceError && status != kAudioHardwareNoError) {
        coreaudio_logerr(status, "Could not remove IOProc");
    }

    /* A callback that still runs looks for the device before the converter */
    if (!coreaudio_voice_out_buf_lock(core, "fini_out_device")) {
        core->device_id = kAudioDeviceUnknown;
        coreaudio_free_converter(core);
        coreaudio_voice_out_buf_unlock(core, "fini_out_device");
    }
}

static void update_out_device_playback_state(CoreaudioVoiceOut *core)
{
    OSStatus status;
    UInt32 isrunning;

    status = coreaudio_get_out_isrunning(core->device_id, &isrunning);
    if (status != kAudioHardwareNoError) {
        if (status != kAudioHardwareBadObjectError) {
            coreaudio_logerr(status,
                             "Could not determine whether device is playing");
        }

        return;
    }

    if (core->enabled) {
        /* start playback */
        if (!isrunning) {
            status = AudioDeviceStart(core->device_id, core->ioprocid);
            if (status != kAudioHardwareBadDeviceError && status != kAudioHardwareNoError) {
                coreaudio_logerr(status, "Could not resume playback");
            }
        }
    } else {
        /* stop playback */
        if (isrunning) {
            status = AudioDeviceStop(core->device_id,
                                     core->ioprocid);
            if (status != kAudioHardwareBadDeviceError && status != kAudioHardwareNoError) {
                coreaudio_logerr(status, "Could not pause playback");
            }
        }
    }
}

/* The ring of a disabled voice has been played out: stop the device */
static void coreaudio_drained_bh(void *opaque)
{
    CoreaudioVoiceOut *core = opaque;
    bool drained;

    if (coreaudio_voice_out_buf_lock(core, "coreaudio_drained_bh")) {
        return;
    }
    /* The voice may have been enabled and disabled again since */
    drained = core->draining && !core->hw.pending_emul;
    if (drained) {
        core->draining = false;
    }
    coreaudio_voice_out_buf_unlock(core, "coreaudio_drained_bh");

    if (drained) {
        update_out_device_playback_state(core);
    }
}

static void restart_out_device(CoreaudioVoiceOut *core, bool set_format)
{
    if (core->device_id) {
        fini_out_device(core);
    }

    init_out_device(core, set_format);

    if (core->device_id) {
        update_out_device_playback_state(core);
    }
}

/* called without BQL. */
static OSStatus handle_voice_out_change(
    AudioObjectID in_object_id,
    UInt32 in_number_addresses,
    const AudioObjectPropertyAddress *in_addresses,
    void *in_client_data)
{
    CoreaudioVoiceOut *core = in_client_data;

    bql_lock();

    restart_out_device(core, true);

    bql_unlock();
    return 0;
}

/*
 * Something else has changed the format of the device: a program that sets it,
 * or the microphone of a headset. Follow it, and do not set it back, which would
 * not work or start a fight. Called without BQL.
 */
static OSStatus handle_out_format_change(
    AudioObjectID in_object_id,
    UInt32 in_number_addresses,
    const AudioObjectPropertyAddress *in_addresses,
    void *in_client_data)
{
    CoreaudioVoiceOut *core = in_client_data;
    AudioStreamBasicDescription format;

    bql_lock();

    if (in_object_id == core->device_id &&
        coreaudio_get_out_streamformat(in_object_id, &format) ==
        kAudioHardwareNoError &&
        !coreaudio_same_format(&format, &core->device_format)) {
        restart_out_device(core, false);
    }

    bql_unlock();
    return 0;
}

static int coreaudio_init_out(HWVoiceOut *hw, struct audsettings *as)
{
    OSStatus status;
    CoreaudioVoiceOut *core = (CoreaudioVoiceOut *)hw;
    int err;
    Audiodev *dev = hw->s->dev;
    AudiodevCoreaudioPerDirectionOptions *cpdo = dev->u.coreaudio.out;
    struct audsettings obt_as;

    /* create mutex */
    err = pthread_mutex_init(&core->buf_mutex, NULL);
    if (err) {
        error_report("coreaudio: Could not create mutex: %s", strerror(err));
        return -1;
    }

    obt_as = *as;
    as = &obt_as;
    as->fmt = AUDIO_FORMAT_F32;
    audio_pcm_init_info(&hw->info, as);

    core->frame_size_setting = audio_buffer_frames(
        qapi_AudiodevCoreaudioPerDirectionOptions_base(cpdo), as, 11610);

    core->buffer_count = cpdo->has_buffer_count ? cpdo->buffer_count : 4;
    core->drained_bh = qemu_bh_new(coreaudio_drained_bh, core);

    status = AudioObjectAddPropertyListener(kAudioObjectSystemObject,
                                            &voice_out_addr,
                                            handle_voice_out_change,
                                            core);
    if (status != kAudioHardwareNoError) {
        coreaudio_playback_logerr(status,
                                  "Could not listen to voice property change");
        qemu_bh_delete(core->drained_bh);
        return -1;
    }

    if (init_out_device(core, true)) {
        status = AudioObjectRemovePropertyListener(kAudioObjectSystemObject,
                                                   &voice_out_addr,
                                                   handle_voice_out_change,
                                                   core);
        if (status != kAudioHardwareNoError) {
            coreaudio_playback_logerr(status,
                                      "Could not remove voice property change listener");
        }

        qemu_bh_delete(core->drained_bh);
        return -1;
    }

    return 0;
}

static void coreaudio_fini_out (HWVoiceOut *hw)
{
    OSStatus status;
    int err;
    CoreaudioVoiceOut *core = (CoreaudioVoiceOut *)hw;

    status = AudioObjectRemovePropertyListener(kAudioObjectSystemObject,
                                               &voice_out_addr,
                                               handle_voice_out_change,
                                               core);
    if (status != kAudioHardwareNoError) {
        coreaudio_logerr(status, "Could not remove voice property change listener");
    }

    fini_out_device(core);
    qemu_bh_delete(core->drained_bh);

    /* destroy mutex */
    err = pthread_mutex_destroy(&core->buf_mutex);
    if (err) {
        error_report("coreaudio: Could not destroy mutex: %s", strerror(err));
    }
}

static void coreaudio_enable_out(HWVoiceOut *hw, bool enable)
{
    CoreaudioVoiceOut *core = (CoreaudioVoiceOut *)hw;

    core->enabled = enable;

    if (coreaudio_voice_out_buf_lock(core, "coreaudio_enable_out")) {
        return;
    }
    if (enable && !core->draining) {
        coreaudio_out_unprime(core);
    }
    core->draining = !enable;
    coreaudio_voice_out_buf_unlock(core, "coreaudio_enable_out");

    /* The device goes on until the ring is empty, see coreaudio_drained_bh() */
    if (enable) {
        update_out_device_playback_state(core);
    }
}

static void audio_coreaudio_class_init(ObjectClass *klass, const void *data)
{
    AudioMixengBackendClass *k = AUDIO_MIXENG_BACKEND_CLASS(klass);

    k->max_voices_out = 1;
    k->max_voices_in = 0;
    k->voice_size_out = sizeof(CoreaudioVoiceOut);
    k->voice_size_in = 0;

    k->init_out = coreaudio_init_out;
    k->fini_out = coreaudio_fini_out;
    /* wrapper for audio_generic_write */
    k->write = coreaudio_write;
    /* wrapper for audio_generic_buffer_get_free */
    k->buffer_get_free = coreaudio_buffer_get_free;
    /* wrapper for audio_generic_get_buffer_out */
    k->get_buffer_out = coreaudio_get_buffer_out;
    /* wrapper for audio_generic_put_buffer_out */
    k->put_buffer_out = coreaudio_put_buffer_out;
    k->enable_out = coreaudio_enable_out;
}

static const TypeInfo audio_types[] = {
    {
        .name = TYPE_AUDIO_COREAUDIO,
        .parent = TYPE_AUDIO_MIXENG_BACKEND,
        .instance_size = sizeof(AudioCoreaudio),
        .class_init = audio_coreaudio_class_init,
    },
};

DEFINE_TYPES(audio_types)
module_obj(TYPE_AUDIO_COREAUDIO);
