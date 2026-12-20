/*
 * urlprobe [URL]: one NSURLSession download, as the Aerials wallpaper
 * extension makes its downloads (its tasks resumed and never connected),
 * with the result or error, or "no answer" after 60 s.  Build: sh
 * foundtest.sh urlprobe; run in the Apple jail as the user.
 */
#import <Foundation/Foundation.h>
#include <stdio.h>

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSString *s = argc > 1 ? @(argv[1]) :
		    @"https://sylvan.apple.com/itunes-assets/Aerials126/v4/51/ff/08/51ff0824-8da5-78f0-e218-9e61264965bb/TA_L_001_thumbnail.png";
		NSURLSession *session = [NSURLSession sessionWithConfiguration:
		    [NSURLSessionConfiguration defaultSessionConfiguration]];
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		NSDate *start = [NSDate date];

		setvbuf(stdout, NULL, _IONBF, 0);
		NSURLSessionDownloadTask *t = [session
		    downloadTaskWithURL:[NSURL URLWithString:s]
		    completionHandler:^(NSURL *loc, NSURLResponse *r, NSError *e) {
			NSDictionary *a = loc != nil ? [[NSFileManager
			    defaultManager] attributesOfItemAtPath:loc.path
			    error:nil] : nil;
			printf("after %.1f s: status %ld, %llu bytes, error %s\n",
			    -[start timeIntervalSinceNow],
			    (long)[(NSHTTPURLResponse *)r statusCode],
			    [a fileSize],
			    e != nil ? e.description.UTF8String : "none");
			dispatch_semaphore_signal(done);
		}];
		[t resume];
		if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW,
		    60 * NSEC_PER_SEC)) != 0)
			printf("no answer in 60 s\n");
	}
	return (0);
}
