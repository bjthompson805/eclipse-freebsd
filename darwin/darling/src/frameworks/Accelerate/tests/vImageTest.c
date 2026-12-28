// Copyright (C) 2026 Lubos Dolezel
//
// Guest test of the 8-bit ARGB functions of vImage. Build it for the guest with the guest cross-compiler:
//   guest-cc.sh -o vImageTest tests/vImageTest.c -framework Accelerate -framework CoreGraphics -framework CoreFoundation
// Error codes and flag values are those of Apple's vImage_Types.h. The scaling
// expectations follow bilinear sampling at pixel centres, edge pixels repeated.
#include <Accelerate/Accelerate.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %d: %s\n", __LINE__, #cond); g_failures++; } } while (0)

static vImage_Buffer makeBuffer(void* data, vImagePixelCount width, vImagePixelCount height, size_t rowBytes)
{
	vImage_Buffer buffer = { data, height, width, rowBytes };
	return buffer;
}

static void testConstants(void)
{
	CHECK(kvImageNoError == 0);
	CHECK(kvImageRoiLargerThanInputBuffer == -21766);
	CHECK(kvImageMemoryAllocationError == -21771);
	CHECK(kvImageNullPointerArgument == -21772);
	CHECK(kvImageInvalidParameter == -21773);
	CHECK(kvImageUnknownFlagsBit == -21775);
	CHECK(kvImageInvalidRowBytes == -21777);
	CHECK(kvImageInvalidImageFormat == -21778);
	CHECK(kvImageUnsupportedConversion == -21783);
	CHECK(kvImageCoreVideoIsAbsent == -21784);

	CHECK(kvImageLeaveAlphaUnchanged == 1);
	CHECK(kvImageCopyInPlace == 2);
	CHECK(kvImageBackgroundColorFill == 4);
	CHECK(kvImageEdgeExtend == 8);
	CHECK(kvImageDoNotTile == 16);
	CHECK(kvImageHighQualityResampling == 32);
	CHECK(kvImageTruncateKernel == 64);
	CHECK(kvImageGetTempBufferSize == 128);

	CHECK(sizeof(vImage_Buffer) == 4 * sizeof(void*));
}

static void testValidation(void)
{
	uint8_t pixels[16] = { 0 };
	vImage_Buffer src = makeBuffer(pixels, 2, 2, 8);
	vImage_Buffer dest = makeBuffer(pixels, 2, 2, 8);

	CHECK(vImageScale_ARGB8888(NULL, &dest, NULL, 0) == kvImageNullPointerArgument);
	CHECK(vImageScale_ARGB8888(&src, NULL, NULL, 0) == kvImageNullPointerArgument);

	vImage_Buffer noData = makeBuffer(NULL, 2, 2, 8);
	CHECK(vImageScale_ARGB8888(&noData, &dest, NULL, 0) == kvImageNullPointerArgument);
	CHECK(vImageScale_ARGB8888(&src, &noData, NULL, 0) == kvImageNullPointerArgument);

	vImage_Buffer empty = makeBuffer(pixels, 0, 2, 8);
	CHECK(vImageScale_ARGB8888(&empty, &dest, NULL, 0) == kvImageInvalidParameter);
	empty = makeBuffer(pixels, 2, 0, 8);
	CHECK(vImageScale_ARGB8888(&src, &empty, NULL, 0) == kvImageInvalidParameter);

	vImage_Buffer shortRows = makeBuffer(pixels, 2, 2, 4);
	CHECK(vImageScale_ARGB8888(&shortRows, &dest, NULL, 0) == kvImageInvalidRowBytes);
	CHECK(vImageScale_ARGB8888(&src, &shortRows, NULL, 0) == kvImageInvalidRowBytes);

	CHECK(vImageScale_ARGB8888(&src, &dest, NULL, 0x10000) == kvImageUnknownFlagsBit);

	// The temporary buffer size query needs no pixel memory and reports no scratch need
	vImage_Buffer q1 = makeBuffer(NULL, 4, 4, 16), q2 = makeBuffer(NULL, 2, 2, 8);
	CHECK(vImageScale_ARGB8888(&q1, &q2, NULL, kvImageGetTempBufferSize) == 0);
}

static void testScaling(void)
{
	// 1:1 copies, with a row stride larger than the row
	uint8_t src1[2 * 12], dest1[2 * 12];
	for (int i = 0; i < (int) sizeof(src1); i++)
		src1[i] = (uint8_t) (i + 1);
	memset(dest1, 0xEE, sizeof(dest1));
	vImage_Buffer s = makeBuffer(src1, 2, 2, 12), d = makeBuffer(dest1, 2, 2, 12);
	CHECK(vImageScale_ARGB8888(&s, &d, NULL, 0) == kvImageNoError);
	CHECK(memcmp(dest1, src1, 8) == 0 && memcmp(dest1 + 12, src1 + 12, 8) == 0);
	CHECK(dest1[8] == 0xEE && dest1[11] == 0xEE); // padding untouched

	// kvImageLeaveAlphaUnchanged keeps the destination's alpha (channel 0 of ARGB)
	memset(dest1, 0x55, sizeof(dest1));
	CHECK(vImageScale_ARGB8888(&s, &d, NULL, kvImageLeaveAlphaUnchanged) == kvImageNoError);
	CHECK(dest1[0] == 0x55 && dest1[1] == src1[1] && dest1[2] == src1[2] && dest1[3] == src1[3]);

	// Upscale a row of two pixels to four; every channel is 0 then 100
	uint8_t two[8] = { 0, 0, 0, 0, 100, 100, 100, 100 }, four[16];
	vImage_Buffer up1 = makeBuffer(two, 2, 1, 8), up2 = makeBuffer(four, 4, 1, 16);
	CHECK(vImageScale_ARGB8888(&up1, &up2, NULL, 0) == kvImageNoError);
	const int expected[4] = { 0, 25, 75, 100 };
	for (int x = 0; x < 4; x++)
		for (int c = 0; c < 4; c++)
			CHECK(abs((int) four[x * 4 + c] - expected[x]) <= 1);

	// Upscaling and downscaling a flat colour keeps it, in a wide destination too
	enum { W = 300 };
	uint8_t* flat = malloc(4 * 4 * 4);
	uint8_t* wide = malloc((size_t) W * 4 * 3);
	for (int i = 0; i < 16; i++)
		memcpy(flat + i * 4, (uint8_t[]) { 255, 10, 200, 90 }, 4);
	vImage_Buffer f = makeBuffer(flat, 4, 4, 16), w = makeBuffer(wide, W, 3, (size_t) W * 4);
	CHECK(vImageScale_ARGB8888(&f, &w, NULL, 0) == kvImageNoError);
	int wrong = 0;
	for (int i = 0; i < W * 3; i++)
		wrong += memcmp(wide + i * 4, (uint8_t[]) { 255, 10, 200, 90 }, 4) != 0;
	CHECK(wrong == 0);

	vImage_Buffer f2 = makeBuffer(flat, 4, 4, 16), small = makeBuffer(four, 1, 1, 4);
	CHECK(vImageScale_ARGB8888(&f2, &small, NULL, 0) == kvImageNoError);
	CHECK(memcmp(four, (uint8_t[]) { 255, 10, 200, 90 }, 4) == 0);
	free(flat);
	free(wide);
}

static void testUnpremultiply(void)
{
	// opaque, half, transparent, and a color larger than its alpha
	uint8_t rgba[16] = { 10, 20, 30, 255,  64, 128, 0, 128,  9, 9, 9, 0,  200, 50, 100, 100 };
	const uint8_t expected[16] = { 10, 20, 30, 255,  128, 255, 0, 128,  0, 0, 0, 0,  255, 128, 255, 100 };
	uint8_t argb[16], out[16];
	for (int i = 0; i < 16; i += 4)
		memcpy(argb + i, (uint8_t[]) { rgba[i + 3], rgba[i], rgba[i + 1], rgba[i + 2] }, 4);

	vImage_Buffer s = makeBuffer(rgba, 2, 2, 8), d = makeBuffer(out, 2, 2, 8), a = makeBuffer(argb, 2, 2, 8);
	CHECK(vImageUnpremultiplyData_RGBA8888(&s, &d, 0) == kvImageNoError);
	CHECK(memcmp(out, expected, 16) == 0);
	CHECK(vImageUnpremultiplyData_RGBA8888(&s, &s, 0) == kvImageNoError); // in place
	CHECK(memcmp(rgba, expected, 16) == 0);
	CHECK(vImageUnpremultiplyData_ARGB8888(&a, &d, 0) == kvImageNoError);
	CHECK(memcmp(out + 4, (uint8_t[]) { 128, 128, 255, 0 }, 4) == 0);

	vImage_Buffer small = makeBuffer(rgba, 1, 2, 8);
	CHECK(vImageUnpremultiplyData_RGBA8888(&small, &d, 0) == kvImageRoiLargerThanInputBuffer);
	CHECK(vImageUnpremultiplyData_RGBA8888(NULL, &d, 0) == kvImageNullPointerArgument);
	CHECK(vImageUnpremultiplyData_RGBA8888(&s, &d, 0x10000) == kvImageUnknownFlagsBit);
}

// Pixels are single letters here: each stands for its four equal channels.
static void setPixels(uint8_t* data, const char* letters)
{
	for (; *letters; letters++, data += 4)
		memset(data, *letters, 4);
}

static int hasPixels(const uint8_t* data, const char* letters)
{
	for (; *letters; letters++, data += 4)
		for (int c = 0; c < 4; c++)
			if (data[c] != (uint8_t) *letters)
				return 0;
	return 1;
}

static void testGeometry(void)
{
	// abc
	// def
	uint8_t src[6 * 4], out[20 * 4];
	const Pixel_8888 back = { '.', '.', '.', '.' };
	setPixels(src, "abcdef");
	vImage_Buffer s = makeBuffer(src, 3, 2, 12), same = makeBuffer(out, 3, 2, 12), turned = makeBuffer(out, 2, 3, 8);

	CHECK(vImageHorizontalReflect_ARGB8888(&s, &same, 0) == kvImageNoError && hasPixels(out, "cbafed"));
	CHECK(vImageVerticalReflect_ARGB8888(&s, &same, 0) == kvImageNoError && hasPixels(out, "defabc"));
	CHECK(vImageHorizontalReflect_ARGB8888(&same, &same, 0) == kvImageNoError && hasPixels(out, "fedcba"));
	CHECK(vImageVerticalReflect_ARGB8888(&same, &same, 0) == kvImageNoError && hasPixels(out, "cbafed"));
	CHECK(vImageHorizontalReflect_ARGB8888(&s, &turned, 0) == kvImageRoiLargerThanInputBuffer);

	CHECK(kRotate90DegreesClockwise == 3 && kRotate90DegreesCounterClockwise == 1);
	CHECK(vImageRotate90_ARGB8888(&s, &same, kRotate0DegreesClockwise, back, 0) == kvImageNoError && hasPixels(out, "abcdef"));
	CHECK(vImageRotate90_ARGB8888(&s, &turned, kRotate90DegreesClockwise, back, 0) == kvImageNoError && hasPixels(out, "daebfc"));
	CHECK(vImageRotate90_ARGB8888(&s, &same, kRotate180DegreesClockwise, back, 0) == kvImageNoError && hasPixels(out, "fedcba"));
	CHECK(vImageRotate90_ARGB8888(&s, &turned, kRotate270DegreesClockwise, back, 0) == kvImageNoError && hasPixels(out, "cfbead"));

	// centred in a larger destination, and cut to a smaller one
	vImage_Buffer large = makeBuffer(out, 5, 4, 20), narrow = makeBuffer(out, 1, 2, 4);
	CHECK(vImageRotate90_ARGB8888(&s, &large, kRotate0DegreesClockwise, back, 0) == kvImageNoError);
	CHECK(hasPixels(out, "......abc..def......"));
	CHECK(vImageRotate90_ARGB8888(&s, &narrow, kRotate0DegreesClockwise, back, 0) == kvImageNoError && hasPixels(out, "be"));
	CHECK(vImageRotate90_ARGB8888(&s, &same, 4, back, 0) == kvImageInvalidParameter);
}

static void testUnimplemented(void)
{
	uint8_t pixels[16] = { 0 };
	vImage_Buffer b = makeBuffer(pixels, 2, 2, 8);
	const uint8_t map[4] = { 3, 2, 1, 0 };

	// Entry points that do no work must not report success
	CHECK(vImagePermuteChannels_ARGB8888(&b, &b, map, 0) == kvImageUnsupportedConversion);

	// vImageBuffer_InitWithCGImage is implemented (see vImageConverterTest.c); without a format or an image it has nothing to read
	vImage_Buffer out = makeBuffer(pixels, 5, 5, 20);
	CHECK(vImageBuffer_InitWithCGImage(&out, NULL, NULL, NULL, 0) == kvImageNullPointerArgument);
	CHECK(vImageBuffer_InitWithCGImage(NULL, NULL, NULL, NULL, 0) == kvImageNullPointerArgument);
}

int main(void)
{
	testConstants();
	testValidation();
	testScaling();
	testUnpremultiply();
	testGeometry();
	testUnimplemented();

	if (g_failures)
	{
		printf("%d failures\n", g_failures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
