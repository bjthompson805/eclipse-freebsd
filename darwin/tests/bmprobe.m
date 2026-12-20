/*
 * bmprobe [PATH]: a bookmark of PATH made and resolved again, as
 * WallpaperAgent keeps the desktop picture (setDesktopImageURL said ok,
 * and its choice had "no files"), with the volume and file properties the
 * bookmark carries.  Build: sh foundtest.sh bmprobe; run in the Apple jail.
 */
#import <Foundation/Foundation.h>
#include <stdio.h>

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSString *p = argc > 1 ? @(argv[1]) :
		    @"/System/Library/Desktop Pictures/Sonoma.heic";
		NSURL *url = [NSURL fileURLWithPath:p], *back;
		NSError *err = nil;
		NSData *bm;
		BOOL stale = NO;
		NSArray *keys = @[NSURLVolumeUUIDStringKey, NSURLVolumeURLKey,
		    NSURLFileResourceIdentifierKey, NSURLVolumeIdentifierKey];

		setvbuf(stdout, NULL, _IONBF, 0);
		NSDictionary *v = [url resourceValuesForKeys:keys error:&err];
		printf("%s\n  values: %s%s\n", p.UTF8String,
		    v.description.UTF8String, err != nil ?
		    err.description.UTF8String : "");
		err = nil;
		bm = [url bookmarkDataWithOptions:0 includingResourceValuesForKeys:
		    nil relativeToURL:nil error:&err];
		printf("  bookmark: %lu bytes%s%s\n", (unsigned long)bm.length,
		    err != nil ? ", " : "", err != nil ?
		    err.description.UTF8String : "");
		if (bm == nil)
			return (1);
		err = nil;
		back = [NSURL URLByResolvingBookmarkData:bm options:0
		    relativeToURL:nil bookmarkDataIsStale:&stale error:&err];
		printf("  resolved: %s, stale %d%s%s\n",
		    back != nil ? back.path.UTF8String : "nil", stale,
		    err != nil ? ", " : "", err != nil ?
		    err.description.UTF8String : "");
		err = nil;
		back = [NSURL URLByResolvingBookmarkData:bm options:
		    NSURLBookmarkResolutionWithoutUI |
		    NSURLBookmarkResolutionWithoutMounting relativeToURL:nil
		    bookmarkDataIsStale:&stale error:&err];
		printf("  resolved (no UI, no mounting): %s%s%s\n",
		    back != nil ? back.path.UTF8String : "nil",
		    err != nil ? ", " : "", err != nil ?
		    err.description.UTF8String : "");
	}
	return (0);
}
