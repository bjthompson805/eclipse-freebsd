/*
 * audiotest: CoreAudio on the native Darwin layer -- Darling's PulseAudio
 * backend over the Mach-O libpulse, to the host's pulse server. Finds the
 * default output device and plays silence through an AudioQueue for a
 * while; buffers coming back means the server consumed them.
 *
 *   ./audiotest [seconds]      default 1.5
 */
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	RATE		48000
#define	FRAMES		4800	/* 100 ms per buffer */
#define	NBUFS		3

static int passed, failed, callbacks;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	fflush(stdout);
	if (ok)
		passed++;
	else
		failed++;
}

static void
refill(void *ud, AudioQueueRef q, AudioQueueBufferRef b)
{

	callbacks++;
	memset(b->mAudioData, 0, b->mAudioDataBytesCapacity);	/* silence */
	b->mAudioDataByteSize = b->mAudioDataBytesCapacity;
	AudioQueueEnqueueBuffer(q, b, 0, NULL);
}

int
main(int argc, char **argv)
{
	double seconds = argc > 1 ? atof(argv[1]) : 1.5;
	AudioObjectPropertyAddress addr = {
		kAudioHardwarePropertyDefaultOutputDevice,
		kAudioObjectPropertyScopeGlobal,
		kAudioObjectPropertyElementMaster,
	};
	AudioDeviceID dev = kAudioObjectUnknown;
	UInt32 size = sizeof(dev);
	AudioStreamBasicDescription fmt;
	AudioQueueRef q = NULL;
	AudioQueueBufferRef bufs[NBUFS];
	CFStringRef name = NULL;
	char buf[256];
	OSStatus st;
	int i;

	st = AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0,
	    NULL, &size, &dev);
	snprintf(buf, sizeof(buf), "default output device (status %d, id %u)",
	    (int)st, (unsigned)dev);
	expect(st == noErr && dev != kAudioObjectUnknown, buf);

	addr.mSelector = kAudioObjectPropertyName;
	size = sizeof(name);
	st = AudioObjectGetPropertyData(dev, &addr, 0, NULL, &size, &name);
	if (st == noErr && name != NULL) {
		CFStringGetCString(name, buf, sizeof(buf),
		    kCFStringEncodingUTF8);
		printf("  device name: %s\n", buf);
		CFRelease(name);
	}

	memset(&fmt, 0, sizeof(fmt));
	fmt.mSampleRate = RATE;
	fmt.mFormatID = kAudioFormatLinearPCM;
	fmt.mFormatFlags = kAudioFormatFlagIsFloat |
	    kAudioFormatFlagIsPacked;
	fmt.mChannelsPerFrame = 2;
	fmt.mBitsPerChannel = 32;
	fmt.mBytesPerFrame = 8;
	fmt.mFramesPerPacket = 1;
	fmt.mBytesPerPacket = 8;
	st = AudioQueueNewOutput(&fmt, refill, NULL, CFRunLoopGetCurrent(),
	    kCFRunLoopCommonModes, 0, &q);
	snprintf(buf, sizeof(buf), "AudioQueueNewOutput float 48 kHz stereo "
	    "(status %d)", (int)st);
	expect(st == noErr && q != NULL, buf);
	if (q == NULL)
		goto out;

	for (i = 0; i < NBUFS; i++) {
		AudioQueueAllocateBuffer(q, FRAMES * fmt.mBytesPerFrame,
		    &bufs[i]);
		refill(NULL, q, bufs[i]);
	}
	callbacks = 0;
	st = AudioQueueStart(q, NULL);
	snprintf(buf, sizeof(buf), "AudioQueueStart (status %d)", (int)st);
	expect(st == noErr, buf);
	printf("playing\n");
	fflush(stdout);

	CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);

	snprintf(buf, sizeof(buf), "buffers consumed while playing: %d in "
	    "%.1f s (100 ms each)", callbacks, seconds);
	expect(callbacks >= (int)(seconds * 10) / 2, buf);
	st = AudioQueueStop(q, true);
	expect(st == noErr, "AudioQueueStop");
	AudioQueueDispose(q, true);
out:
	printf("audiotest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
