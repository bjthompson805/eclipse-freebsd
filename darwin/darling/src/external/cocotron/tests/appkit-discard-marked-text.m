// Copyright (C) 2026 Lubos Dolezel
//
// Licensed under the MIT license, the same as the rest of this project.
//
// -[NSTextInputContext discardMarkedText] tells the input system to drop the
// conversion; the client clears its own marked text, and is not sent anything.
// The client here is built like World of Warcraft's: its -unmarkText sets empty
// marked text, which discards the context's. When the context answered with
// -unmarkText, the two called each other until the stack ran out.
#import <AppKit/AppKit.h>
#include <stdio.h>

static int discards, unmarks, sets;

@interface DiscardingClient : NSView <NSTextInputClient> {
    NSString *_marked;
}
@end

@implementation DiscardingClient
- (BOOL) acceptsFirstResponder { return YES; }
- (void) discardMarkedText {
    // stop the recursion before it takes the test down
    if (++discards > 10)
        return;
    [[self inputContext] discardMarkedText];
}
- (void) setMarkedText: (id) string selectedRange: (NSRange) selected replacementRange: (NSRange) replacement {
    sets++;
    _marked = [string copy];
    if ([_marked length] == 0)
        [self discardMarkedText];
}
- (void) unmarkText {
    unmarks++;
    [self setMarkedText: @"" selectedRange: NSMakeRange(0, 0) replacementRange: NSMakeRange(NSNotFound, 0)];
}
- (BOOL) hasMarkedText { return [_marked length] != 0; }
- (NSRange) markedRange { return [self hasMarkedText] ? NSMakeRange(0, [_marked length]) : NSMakeRange(NSNotFound, 0); }
- (NSRange) selectedRange { return NSMakeRange(0, 0); }
- (void) insertText: (id) string replacementRange: (NSRange) range {}
- (void) doCommandBySelector: (SEL) selector {}
- (NSAttributedString *) attributedSubstringForProposedRange: (NSRange) range actualRange: (NSRangePointer) actual { return nil; }
- (NSArray *) validAttributesForMarkedText { return @[]; }
- (NSRect) firstRectForCharacterRange: (NSRange) range actualRange: (NSRangePointer) actual { return NSZeroRect; }
- (NSUInteger) characterIndexForPoint: (NSPoint) point { return 0; }
@end

static BOOL counted(const char *what, int wantDiscards, int wantUnmarks, int wantSets) {
    BOOL ok = discards == wantDiscards && unmarks == wantUnmarks && sets == wantSets;

    printf("%s %s: discard %d unmark %d set %d\n", ok ? "PASS" : "FAIL", what, discards, unmarks, sets);
    discards = unmarks = sets = 0;
    return ok;
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        DiscardingClient *client = [[DiscardingClient alloc] initWithFrame: NSMakeRect(0, 0, 10, 10)];
        BOOL passed = [client inputContext] != nil;

        // without marked text
        [client discardMarkedText];
        passed &= counted("discarding sends the client nothing", 1, 0, 0);
        [client unmarkText];
        passed &= counted("unmarking ends", 1, 1, 1);

        // with marked text
        [client setMarkedText: @"ab" selectedRange: NSMakeRange(2, 0) replacementRange: NSMakeRange(NSNotFound, 0)];
        passed &= [client hasMarkedText];
        [client unmarkText];
        passed &= counted("unmarking marked text ends", 1, 1, 2);
        passed &= ![client hasMarkedText];

        printf("discard marked text: %s\n", passed ? "PASS" : "FAIL");
        return passed ? 0 : 1;
    }
}
