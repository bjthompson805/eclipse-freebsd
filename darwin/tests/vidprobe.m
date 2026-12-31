/*
 * vidprobe [-s] [VIDEO...]: the video decoders VideoToolbox offers
 * (VTCopyVideoDecoderList), whether it calls a codec's decoding hardware
 * (VTIsHardwareDecodeSupported), and each VIDEO's pictures as AVFoundation
 * decodes them (AVAssetReader): how many, their size and pixel format, the
 * time taken, and the first one's average brightness (0: nothing drawn).
 * -s: a checksum of each picture too, "sum N X".  Two decoders of a video
 * have to agree on all of them.  (Of 10-bit pictures, whoever decoded them,
 * AVFoundation gives the values above 0x8000 less one, of 16 bits: FFmpeg's
 * P010 isn't the same to the bit.)
 *
 * The frameworks are loaded at run time (Darling's aren't the Apple
 * root's).  Build: sh foundtest.sh vidprobe; run in the Apple jail as the
 * user, in the user's session (launchctl asuser).
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#define	FW	"/System/Library/Frameworks/"

static void *
load(const char *path)
{
	void *h = dlopen(path, RTLD_NOW);

	if (h == NULL)
		printf("dlopen %s: %s\n", path, dlerror());
	return (h);
}

static const char *
fourcc(uint32_t v, char *s)
{
	int i;

	for (i = 0; i < 4; i++) {
		s[i] = v >> (24 - 8 * i);
		if (s[i] < ' ' || s[i] > '~')
			s[i] = '.';
	}
	s[4] = '\0';
	return (s);
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec + ts.tv_nsec / 1e9);
}

static void
decoders(void *vt)
{
	static const uint32_t codecs[] = { 'avc1', 'hvc1', 'vp09', 'av01' };
	static const char * const capabilities[] = {
		"VTCopyHEVCDecoderCapabilitiesDictionary",
		"VTCopyVP9DecoderCapabilitiesDictionary",
		"VTCopyAV1DecoderCapabilitiesDictionary",
	};
	int32_t (*list)(CFDictionaryRef, CFArrayRef *) =
	    dlsym(vt, "VTCopyVideoDecoderList");
	Boolean (*hw)(uint32_t) = dlsym(vt, "VTIsHardwareDecodeSupported");
	CFArrayRef a = NULL;
	char s[5];
	int32_t e;
	size_t i;

	if (list == NULL || hw == NULL) {
		printf("VideoToolbox has no decoder list\n");
		return;
	}
	e = list(NULL, &a);
	printf("decoder list: %d\n", e);
	for (NSDictionary *d in (__bridge NSArray *)a) {
		uint32_t c = [d[@"CodecType"] unsignedIntValue];

		printf("  %s %s%s\n", fourcc(c, s),
		    [[d[@"DecoderID"] description] UTF8String] ?: "?",
		    [d[@"IsHardwareAccelerated"] boolValue] ? " hardware" : "");
	}
	for (i = 0; i < sizeof(codecs) / sizeof(codecs[0]); i++)
		printf("hardware %s: %s\n", fourcc(codecs[i], s),
		    hw(codecs[i]) ? "yes" : "no");
	/* the profiles and levels, by which QuickTime Player goes */
	for (i = 0; i < sizeof(capabilities) / sizeof(capabilities[0]); i++) {
		CFDictionaryRef (*copy)(void) = dlsym(vt, capabilities[i]);
		CFDictionaryRef d = copy != NULL ? copy() : NULL;

		printf("%s: %s\n", capabilities[i], d == NULL ? "none" :
		    [[(__bridge NSDictionary *)d description] UTF8String]);
		if (d != NULL)
			CFRelease(d);
	}
}

static bool sums;

/* n bytes more in the checksum h (FNV-1a, by 8 bytes). */
static uint64_t
sum_add(uint64_t h, const uint8_t *p, size_t n)
{
	uint64_t v;

	for (; n >= 8; n -= 8, p += 8) {
		memcpy(&v, p, 8);
		h = (h ^ v) * 0x100000001b3;
		h ^= h >> 32;
	}
	for (; n > 0; n--)
		h = (h ^ *p++) * 0x100000001b3;
	return (h);
}

static int
video(void *cm, void *cv, NSString *path)
{
	void *(*image)(void *) = dlsym(cm, "CMSampleBufferGetImageBuffer");
	int32_t (*lock)(void *, uint64_t) =
	    dlsym(cv, "CVPixelBufferLockBaseAddress");
	int32_t (*unlock)(void *, uint64_t) =
	    dlsym(cv, "CVPixelBufferUnlockBaseAddress");
	size_t (*width)(void *) = dlsym(cv, "CVPixelBufferGetWidth");
	size_t (*height)(void *) = dlsym(cv, "CVPixelBufferGetHeight");
	uint32_t (*format)(void *) = dlsym(cv, "CVPixelBufferGetPixelFormatType");
	uint8_t *(*plane)(void *, size_t) =
	    dlsym(cv, "CVPixelBufferGetBaseAddressOfPlane");
	size_t (*stride)(void *, size_t) =
	    dlsym(cv, "CVPixelBufferGetBytesPerRowOfPlane");
	NSError * __autoreleasing err = nil;
	id asset, tracks, reader, out;
	double t0 = now(), t1 = 0;
	unsigned n = 0;
	void *sb, *pb;
	char s[5];

	printf("%s:\n", path.lastPathComponent.UTF8String);
	asset = ((id (*)(id, SEL, id, id))objc_msgSend)(
	    objc_getClass("AVURLAsset"), @selector(URLAssetWithURL:options:),
	    [NSURL fileURLWithPath:path], nil);
	tracks = ((id (*)(id, SEL, id))objc_msgSend)(asset,
	    @selector(tracksWithMediaType:), @"vide");
	if ([tracks count] == 0) {
		printf("  no video track\n");
		return (1);
	}
	reader = ((id (*)(id, SEL, id, NSError * __autoreleasing *))
	    objc_msgSend)(objc_getClass("AVAssetReader"),
	    @selector(assetReaderWithAsset:error:), asset, &err);
	if (reader == nil) {
		printf("  no reader: %s\n", err.description.UTF8String);
		return (1);
	}
	/* 420v, or x420 for 10 bits: what decoders write themselves */
	out = ((id (*)(id, SEL, id, id))objc_msgSend)(
	    objc_getClass("AVAssetReaderTrackOutput"),
	    @selector(assetReaderTrackOutputWithTrack:outputSettings:),
	    tracks[0], @{ @"PixelFormatType" : @[ @((uint32_t)'420v'),
	    @((uint32_t)'x420') ] });
	((void (*)(id, SEL, id))objc_msgSend)(reader, @selector(addOutput:), out);
	if (!((BOOL (*)(id, SEL))objc_msgSend)(reader, @selector(startReading))) {
		err = [reader performSelector:@selector(error)];
		printf("  not started: %s\n", err.description.UTF8String);
		return (1);
	}
	while ((sb = ((void *(*)(id, SEL))objc_msgSend)(out,
	    @selector(copyNextSampleBuffer))) != NULL) {
		if ((pb = image(sb)) != NULL && n++ == 0) {
			uint64_t sum = 0;
			size_t x, y, w = width(pb), h = height(pb);
			uint32_t f = format(pb);
			bool wide = f == 'x420' || f == 'xf20';

			t1 = now();
			lock(pb, 1);
			for (y = 0; y < h; y++) {
				uint8_t *p = plane(pb, 0) + y * stride(pb, 0);

				for (x = 0; x < w; x++)
					sum += wide ? p[2 * x + 1] : p[x];
			}
			unlock(pb, 1);
			printf("  first picture after %.2f s: %zux%zu %s, "
			    "brightness %.1f\n", t1 - t0, w, h, fourcc(f, s),
			    (double)sum / (w * h));
		}
		if (pb != NULL && sums) {
			uint64_t h = 0xcbf29ce484222325;
			uint32_t f = format(pb);
			size_t y, bytes = width(pb) *
			    (f == 'x420' || f == 'xf20' ? 2 : 1);

			lock(pb, 1);
			for (y = 0; y < height(pb); y++)
				h = sum_add(h, plane(pb, 0) +
				    y * stride(pb, 0), bytes);
			for (y = 0; y < height(pb) / 2; y++)
				h = sum_add(h, plane(pb, 1) +
				    y * stride(pb, 1), bytes);
			unlock(pb, 1);
			printf("sum %u %016llx\n", n, h);
		}
		CFRelease(sb);
	}
	err = [reader performSelector:@selector(error)];
	printf("  %u pictures in %.2f s%s%s\n", n, now() - t0,
	    err != nil ? ", " : "", err != nil ? err.description.UTF8String : "");
	return (n == 0 || err != nil);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		void *vt, *cm, *cv, *av;
		int i, rc = 0;

		setvbuf(stdout, NULL, _IONBF, 0);
		vt = load(FW "VideoToolbox.framework/VideoToolbox");
		cm = load(FW "CoreMedia.framework/CoreMedia");
		cv = load(FW "CoreVideo.framework/CoreVideo");
		av = load(FW "AVFoundation.framework/AVFoundation");
		if (vt == NULL || cm == NULL || cv == NULL || av == NULL)
			return (1);
		/* as browsers do: without it a process gets no VP9 */
		void (*reg)(uint32_t) = dlsym(vt,
		    "VTRegisterSupplementalVideoDecoderIfAvailable");

		if (reg != NULL)
			reg('vp09');
		decoders(vt);
		for (i = 1; i < argc; i++) {
			if (strcmp(argv[i], "-s") == 0)
				sums = true;
			else
				rc |= video(cm, cv, @(argv[i]));
		}
		return (rc);
	}
}
