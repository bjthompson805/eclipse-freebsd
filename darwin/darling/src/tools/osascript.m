/*
This file is part of Darling.

Copyright (C) 2026 Darling developers

Darling is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Darling is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Darling.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
 * osascript(1) for a part of AppleScript. There is no AppleScript component in
 * Darling (NSAppleScript and OSAKit are stubs), so this tool reads the script
 * itself. It knows variables, text, integers, files, and these commands of the
 * Standard Additions (AppleScript Language Guide, "Commands Reference"):
 *
 *	the clipboard [as TYPE]		set the clipboard to VALUE
 *	open for access FILE [with write permission]
 *	close access FILE		set eof FILE to INTEGER
 *	read FILE [as TYPE]		write VALUE to FILE [as TYPE]
 *	POSIX file TEXT			POSIX path of FILE
 *
 * Anything else is a syntax error, found before any of the script has run.
 */

#import <AppKit/NSPasteboard.h>
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// AppleScript's error numbers (AppleScript Language Guide, "Error Numbers and Error Messages").
enum {
	kErrDiskFull = -34,
	kErrIO = -36,
	kErrNotOpen = -38,
	kErrEndOfFile = -39,
	kErrNotFound = -43,
	kErrPermission = -54,
	kErrCoercion = -1700,
	kErrSyntax = -2741,
	kErrUndefined = -2753,
};

static NSString *const ScriptError = @"ScriptError";

static void fail(int number, NSString *format, ...) __attribute__((noreturn, format(__NSString__, 2, 3)));
static void fail(int number, NSString *format, ...)
{
	va_list args;
	va_start(args, format);
	NSString *message = [[[NSString alloc] initWithFormat: format arguments: args] autorelease];
	va_end(args);
	@throw [NSException exceptionWithName: ScriptError
	                               reason: message
	                             userInfo: @{ @"number": @(number) }];
}

static void failErrno(int error, NSString *path)
{
	switch (error)
	{
		case ENOENT:
		case ENOTDIR:
			fail(kErrNotFound, @"File %@ wasn\u2019t found.", path);
		case EACCES:
		case EPERM:
		case EROFS:
			fail(kErrPermission, @"File permission error.");
		case ENOSPC:
			fail(kErrDiskFull, @"The disk is full.");
		default:
			fail(kErrIO, @"I/O error: %s.", strerror(error));
	}
}

static void failCoercion(void)
{
	fail(kErrCoercion, @"Can\u2019t make some data into the expected type.");
}

#pragma mark - Types

// Data with the four-character code of its class: «data PNGf...».
@interface TypedData : NSObject
@property (copy) NSString *code;
@property (retain) NSData *data;
@end

@implementation TypedData
- (void) dealloc
{
	[_code release];
	[_data release];
	[super dealloc];
}
+ (TypedData *) dataWithCode: (NSString *) code data: (NSData *) data
{
	TypedData *result = [[[TypedData alloc] init] autorelease];
	result.code = code;
	result.data = data;
	return result;
}
@end

static BOOL isTextCode(NSString *code)
{
	return [@[ @"ctxt", @"TEXT", @"utxt", @"utf8", @"ut16" ] containsObject: code];
}

// The pasteboard types of the class codes that hold data.
static NSDictionary *pasteboardTypes(void)
{
	return @{
		@"PNGf": NSPasteboardTypePNG,
		@"TIFF": NSPasteboardTypeTIFF,
		@"JPEG": @"public.jpeg",
		@"GIFf": @"com.compuserve.gif",
		@"HTML": NSPasteboardTypeHTML,
		@"RTF ": NSPasteboardTypeRTF,
	};
}

#pragma mark - Tokens

typedef enum { TokenWord, TokenString, TokenInteger, TokenClass, TokenPunctuation, TokenEnd } TokenKind;

@interface Token : NSObject
@property TokenKind kind;
@property (copy) NSString *text;
@end

@implementation Token
- (void) dealloc
{
	[_text release];
	[super dealloc];
}
@end

static void addToken(NSMutableArray *tokens, TokenKind kind, NSString *text)
{
	Token *token = [[[Token alloc] init] autorelease];
	token.kind = kind;
	token.text = text;
	[tokens addObject: token];
}

static BOOL isWordCharacter(unichar c)
{
	return c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static NSString *stringToken(NSString *line, NSUInteger *position)
{
	NSMutableString *text = [NSMutableString string];
	NSUInteger length = [line length];

	for (NSUInteger i = *position + 1; i < length; i++)
	{
		unichar c = [line characterAtIndex: i];

		if (c == '"')
		{
			*position = i + 1;
			return text;
		}
		if (c == '\\')
		{
			if (++i == length)
				break;
			c = [line characterAtIndex: i];
			if (c == 'n')
				c = '\n';
			else if (c == 'r')
				c = '\r';
			else if (c == 't')
				c = '\t';
			else if (c != '"' && c != '\\')
				fail(kErrSyntax, @"Expected \u201c\"\u201d but found unknown token.");
		}
		[text appendFormat: @"%C", c];
	}
	fail(kErrSyntax, @"Expected \u201c\"\u201d but found end of script.");
}

static NSArray *tokenize(NSString *line)
{
	NSMutableArray *tokens = [NSMutableArray array];
	NSUInteger length = [line length], i = 0;

	while (i < length)
	{
		unichar c = [line characterAtIndex: i];

		if ([[NSCharacterSet whitespaceAndNewlineCharacterSet] characterIsMember: c])
			i++;
		else if (c == '#' || (c == '-' && i + 1 < length && [line characterAtIndex: i + 1] == '-'))
			break;
		else if (c == '"')
			addToken(tokens, TokenString, stringToken(line, &i));
		else if (c == '(' || c == ')')
		{
			addToken(tokens, TokenPunctuation, [line substringWithRange: NSMakeRange(i, 1)]);
			i++;
		}
		else if (c == 0x00ab)
		{
			// «class PNGf»: the code is exactly four characters, which may be spaces.
			NSRange rest = NSMakeRange(i, length - i);
			NSRange end = [line rangeOfString: @"\u00bb" options: 0 range: rest];
			NSString *prefix = @"\u00abclass ";

			if (end.location != i + [prefix length] + 4 ||
			    ![[line substringWithRange: NSMakeRange(i, [prefix length])] isEqual: prefix])
				fail(kErrSyntax, @"Expected class name but found unknown token.");
			addToken(tokens, TokenClass, [line substringWithRange: NSMakeRange(end.location - 4, 4)]);
			i = end.location + 1;
		}
		else if (isWordCharacter(c))
		{
			NSUInteger start = i;
			while (i < length && isWordCharacter([line characterAtIndex: i]))
				i++;
			NSString *text = [line substringWithRange: NSMakeRange(start, i - start)];
			BOOL number = [text rangeOfCharacterFromSet:
				[[NSCharacterSet characterSetWithCharactersInString: @"0123456789"] invertedSet]].location == NSNotFound;
			if (!number && c >= '0' && c <= '9')
				fail(kErrSyntax, @"Expected end of line but found \u201c%@\u201d.", text);
			addToken(tokens, number ? TokenInteger : TokenWord, text);
		}
		else
			fail(kErrSyntax, @"Expected expression but found \u201c%C\u201d.", c);
	}
	addToken(tokens, TokenEnd, @"end of line");
	return tokens;
}

#pragma mark - Interpreter

/*
 * The script is gone through twice: with _running unset only its syntax is
 * checked and every value is null, and then it runs.
 */
@interface Interpreter : NSObject
{
	NSArray *_tokens;
	NSUInteger _position;
	BOOL _running;
	NSMutableDictionary *_variables;
	NSMutableIndexSet *_openFiles;
}
- (id) interpretLines: (NSArray *) lines running: (BOOL) running;
@end

@implementation Interpreter

- (instancetype) init
{
	if ((self = [super init]))
	{
		_variables = [[NSMutableDictionary alloc] init];
		_openFiles = [[NSMutableIndexSet alloc] init];
	}
	return self;
}

- (void) dealloc
{
	[_tokens release];
	[_variables release];
	[_openFiles release];
	[super dealloc];
}

- (Token *) token
{
	return [_tokens objectAtIndex: _position];
}

- (void) failExpecting: (NSString *) what
{
	fail(kErrSyntax, @"Expected %@ but found \u201c%@\u201d.", what, [self token].text);
}

// Takes the words, in any case, if all of them are next.
- (BOOL) accept: (NSString *) words
{
	NSArray *list = [words componentsSeparatedByString: @" "];

	for (NSUInteger i = 0; i < [list count]; i++)
	{
		if (_position + i >= [_tokens count])
			return NO;
		Token *token = [_tokens objectAtIndex: _position + i];
		if (token.kind != TokenWord && token.kind != TokenPunctuation)
			return NO;
		if ([token.text caseInsensitiveCompare: [list objectAtIndex: i]] != NSOrderedSame)
			return NO;
	}
	_position += [list count];
	return YES;
}

- (void) expect: (NSString *) words
{
	if (![self accept: words])
		[self failExpecting: [NSString stringWithFormat: @"\u201c%@\u201d", words]];
}

// The four-character code of the class named next.
- (NSString *) parseType
{
	Token *token = [self token];

	if (token.kind == TokenClass)
	{
		NSString *code = token.text;
		if (!isTextCode(code) && ![code isEqual: @"furl"] && [pasteboardTypes() objectForKey: code] == nil)
			fail(kErrSyntax, @"The class \u00abclass %@\u00bb isn\u2019t supported.", code);
		_position++;
		return code;
	}
	if ([self accept: @"unicode text"])
		return @"utxt";
	if ([self accept: @"text"] || [self accept: @"string"])
		return @"ctxt";
	if ([self accept: @"TIFF picture"])
		return @"TIFF";
	if ([self accept: @"JPEG picture"])
		return @"JPEG";
	if ([self accept: @"GIF picture"])
		return @"GIFf";
	[self failExpecting: @"class name"];
	return nil;
}

- (NSString *) parseOptionalType
{
	return [self accept: @"as"] ? [self parseType] : nil;
}

#pragma mark Values

static NSURL *fileFromValue(id value)
{
	if ([value isKindOfClass: [NSURL class]])
		return value;
	if ([value isKindOfClass: [NSString class]])
	{
		// Text naming a file is an HFS path, but a POSIX path works too.
		if ([value hasPrefix: @"/"])
			return [NSURL fileURLWithPath: value];
		CFURLRef url = CFURLCreateWithFileSystemPath(NULL, (CFStringRef) value, kCFURLHFSPathStyle, false);
		if (url != NULL)
			return [(NSURL *) url autorelease];
	}
	failCoercion();
	return nil;
}

static NSString *posixPath(NSURL *file)
{
	NSString *path = [file path];
	BOOL directory = NO;

	// The path of a folder ends in a slash.
	if ([[NSFileManager defaultManager] fileExistsAtPath: path isDirectory: &directory] && directory &&
	    ![path hasSuffix: @"/"])
		path = [path stringByAppendingString: @"/"];
	return path;
}

static id coerce(id value, NSString *code)
{
	if (isTextCode(code))
	{
		if ([value isKindOfClass: [NSString class]])
			return value;
		if ([value isKindOfClass: [NSNumber class]])
			return [value stringValue];
	}
	else if ([code isEqual: @"furl"])
	{
		if ([value isKindOfClass: [NSURL class]])
			return value;
	}
	else if ([value isKindOfClass: [TypedData class]] && [((TypedData *) value).code isEqual: code])
		return value;
	failCoercion();
	return nil;
}

#pragma mark Clipboard

static id clipboardFile(NSPasteboard *pasteboard)
{
	NSString *string = [pasteboard stringForType: NSPasteboardTypeFileURL];
	NSURL *url = string != nil ? [NSURL URLWithString: string] : nil;
	return [url isFileURL] ? url : nil;
}

static id clipboardValue(NSString *code)
{
	NSPasteboard *pasteboard = [NSPasteboard generalPasteboard];
	id value = nil;

	if (code == nil)
	{
		value = [pasteboard stringForType: NSPasteboardTypeString];
		if (value == nil)
			value = clipboardFile(pasteboard);
		if (value == nil)
		{
			NSDictionary *types = pasteboardTypes();
			for (NSString *candidate in [[types allKeys] sortedArrayUsingSelector: @selector(compare:)])
			{
				NSData *data = [pasteboard dataForType: [types objectForKey: candidate]];
				if ([data length] > 0)
					return [TypedData dataWithCode: candidate data: data];
			}
		}
		return value != nil ? value : @"";
	}

	if (isTextCode(code))
		value = [pasteboard stringForType: NSPasteboardTypeString];
	else if ([code isEqual: @"furl"])
		value = clipboardFile(pasteboard);
	else
	{
		NSData *data = [pasteboard dataForType: [pasteboardTypes() objectForKey: code]];
		if ([data length] > 0)
			value = [TypedData dataWithCode: code data: data];
	}
	if (value == nil)
		failCoercion();
	return value;
}

static void setClipboard(id value)
{
	NSPasteboard *pasteboard = [NSPasteboard generalPasteboard];
	BOOL ok;

	if ([value isKindOfClass: [NSNumber class]])
		value = [value stringValue];

	if ([value isKindOfClass: [NSURL class]])
	{
		[pasteboard clearContents];
		ok = [pasteboard writeObjects: @[ value ]];
	}
	else if ([value isKindOfClass: [TypedData class]])
	{
		TypedData *typed = value;
		NSString *type = [pasteboardTypes() objectForKey: typed.code];
		[pasteboard declareTypes: @[ type ] owner: nil];
		ok = [pasteboard setData: typed.data forType: type];
	}
	else
	{
		[pasteboard declareTypes: @[ NSPasteboardTypeString ] owner: nil];
		ok = [pasteboard setString: value forType: NSPasteboardTypeString];
	}
	if (!ok)
		fail(kErrIO, @"The clipboard couldn\u2019t be set.");
}

#pragma mark Files

// Gives the descriptor of a file reference number, or opens the file; *opened says which.
- (int) descriptorForFile: (id) value flags: (int) flags opened: (BOOL *) opened
{
	*opened = NO;
	if ([value isKindOfClass: [NSNumber class]])
	{
		// Only what this script opened: never the tool's own descriptors.
		NSInteger number = [value integerValue];
		if (number < 0 || ![_openFiles containsIndex: number])
			fail(kErrNotOpen, @"File not open.");
		return (int) number;
	}

	NSString *path = [fileFromValue(value) path];
	int fd = open([path fileSystemRepresentation], flags | O_CLOEXEC, 0666);
	if (fd < 0)
		failErrno(errno, path);
	*opened = YES;
	return fd;
}

- (NSNumber *) openFile: (id) value forWriting: (BOOL) writing
{
	BOOL opened;

	if ([value isKindOfClass: [NSNumber class]])
		failCoercion();
	int fd = [self descriptorForFile: value flags: writing ? O_RDWR | O_CREAT : O_RDONLY opened: &opened];
	[_openFiles addIndex: fd];
	return @(fd);
}

- (void) closeFile: (id) value
{
	BOOL opened;

	if (![value isKindOfClass: [NSNumber class]])
	{
		// A file may be closed by name: close what this script has open of it.
		struct stat wanted, st;
		if (stat([[fileFromValue(value) path] fileSystemRepresentation], &wanted) != 0)
			fail(kErrNotOpen, @"File not open.");
		NSUInteger index = [_openFiles firstIndex];
		while (index != NSNotFound && (fstat((int) index, &st) != 0 || st.st_dev != wanted.st_dev || st.st_ino != wanted.st_ino))
			index = [_openFiles indexGreaterThanIndex: index];
		if (index == NSNotFound)
			fail(kErrNotOpen, @"File not open.");
		value = @(index);
	}
	int fd = [self descriptorForFile: value flags: 0 opened: &opened];
	[_openFiles removeIndex: fd];
	if (close(fd) != 0)
		failErrno(errno, @"");
}

- (void) setEndOfFile: (id) value to: (id) size
{
	BOOL opened;

	if (![size isKindOfClass: [NSNumber class]])
		failCoercion();
	int fd = [self descriptorForFile: value flags: O_RDWR | O_CREAT opened: &opened];
	int error = ftruncate(fd, [size longLongValue]) != 0 ? errno : 0;
	if (opened)
		close(fd);
	if (error != 0)
		failErrno(error, @"");
}

- (id) readFile: (id) value as: (NSString *) code
{
	NSMutableData *data = [NSMutableData data];
	char buffer[65536];
	ssize_t count;
	BOOL opened;

	int fd = [self descriptorForFile: value flags: O_RDONLY opened: &opened];
	while ((count = read(fd, buffer, sizeof(buffer))) > 0 || (count < 0 && errno == EINTR))
	{
		if (count > 0)
			[data appendBytes: buffer length: count];
	}
	int error = count < 0 ? errno : 0;
	if (opened)
		close(fd);
	if (error != 0)
		failErrno(error, @"");
	if ([data length] == 0)
		fail(kErrEndOfFile, @"End of file error.");

	if (code != nil && !isTextCode(code))
	{
		if ([code isEqual: @"furl"])
			failCoercion();
		return [TypedData dataWithCode: code data: data];
	}

	// Text is in the primary encoding unless a class says otherwise.
	NSStringEncoding encoding = NSMacOSRomanStringEncoding;
	if ([code isEqual: @"utf8"])
		encoding = NSUTF8StringEncoding;
	else if ([code isEqual: @"utxt"] || [code isEqual: @"ut16"])
		encoding = NSUTF16BigEndianStringEncoding;
	NSString *string = [[[NSString alloc] initWithData: data encoding: encoding] autorelease];
	if (string == nil)
		failCoercion();
	return string;
}

- (void) write: (id) value toFile: (id) file as: (NSString *) code
{
	NSData *data = nil;
	BOOL opened;

	if (code != nil)
		value = coerce(value, code);
	if ([value isKindOfClass: [TypedData class]])
		data = ((TypedData *) value).data;
	else if ([value isKindOfClass: [NSString class]])
	{
		NSStringEncoding encoding = NSMacOSRomanStringEncoding;
		if ([code isEqual: @"utf8"])
			encoding = NSUTF8StringEncoding;
		else if ([code isEqual: @"utxt"] || [code isEqual: @"ut16"])
			encoding = NSUTF16BigEndianStringEncoding;
		data = [value dataUsingEncoding: encoding];
	}
	if (data == nil)
		failCoercion();

	int fd = [self descriptorForFile: file flags: O_RDWR | O_CREAT opened: &opened];
	const char *bytes = [data bytes];
	size_t left = [data length];
	int error = 0;
	while (left > 0)
	{
		ssize_t count = write(fd, bytes, left);
		if (count < 0)
		{
			if (errno == EINTR)
				continue;
			error = errno;
			break;
		}
		bytes += count;
		left -= count;
	}
	if (opened && close(fd) != 0 && error == 0)
		error = errno;
	if (error != 0)
		failErrno(error, @"");
}

#pragma mark Grammar

- (id) parsePrimary
{
	Token *token = [self token];

	if (token.kind == TokenString)
	{
		_position++;
		return token.text;
	}
	if (token.kind == TokenInteger)
	{
		_position++;
		return @([token.text longLongValue]);
	}
	if ([self accept: @"("])
	{
		id value = [self parseExpression];
		[self expect: @")"];
		return value;
	}
	if ([self accept: @"the clipboard"])
	{
		NSString *code = [self parseOptionalType];
		return _running ? clipboardValue(code) : [NSNull null];
	}
	if ([self accept: @"POSIX file"])
	{
		id path = [self parsePrimary];
		if (!_running)
			return [NSNull null];
		if (![path isKindOfClass: [NSString class]])
			failCoercion();
		return [NSURL fileURLWithPath: path];
	}
	if ([self accept: @"POSIX path of"] || [self accept: @"the POSIX path of"])
	{
		id file = [self parsePrimary];
		return _running ? posixPath(fileFromValue(file)) : [NSNull null];
	}
	if ([self accept: @"open for access"])
	{
		id file = [self parsePrimary];
		BOOL writing = [self accept: @"with write permission"];
		if (!writing)
			[self accept: @"without write permission"];
		return _running ? [self openFile: file forWriting: writing] : [NSNull null];
	}
	if ([self accept: @"read"])
	{
		id file = [self parsePrimary];
		NSString *code = [self parseOptionalType];
		return _running ? [self readFile: file as: code] : [NSNull null];
	}
	if (token.kind == TokenWord)
	{
		// A name directly followed by another name is a command or phrase that isn't known here.
		Token *next = [_tokens objectAtIndex: _position + 1];
		BOOL phrase = next.kind == TokenString || next.kind == TokenInteger ||
			(next.kind == TokenWord && ![@[ @"as", @"to", @"with", @"without" ] containsObject: [next.text lowercaseString]]);
		if (phrase)
			fail(kErrSyntax, @"\u201c%@ %@\u201d isn\u2019t supported by Darling\u2019s osascript.", token.text, next.text);
		_position++;
		if (!_running)
			return [NSNull null];
		id value = [_variables objectForKey: [token.text lowercaseString]];
		if (value == nil)
			fail(kErrUndefined, @"The variable %@ is not defined.", token.text);
		return value;
	}
	[self failExpecting: @"expression"];
	return nil;
}

- (id) parseExpression
{
	id value = [self parsePrimary];
	NSString *code;

	while ((code = [self parseOptionalType]) != nil)
	{
		if (_running)
			value = coerce(value, code);
	}
	return value;
}

// Returns the statement's result, or nil for one without.
- (id) parseStatement
{
	if ([self accept: @"set the clipboard to"])
	{
		id value = [self parseExpression];
		if (_running)
			setClipboard(value);
		return nil;
	}
	if ([self accept: @"set eof"])
	{
		[self accept: @"of"];
		id file = [self parsePrimary];
		[self expect: @"to"];
		id size = [self parseExpression];
		if (_running)
			[self setEndOfFile: file to: size];
		return nil;
	}
	if ([self accept: @"set"])
	{
		Token *name = [self token];
		if (name.kind != TokenWord)
			[self failExpecting: @"identifier"];
		_position++;
		[self expect: @"to"];
		id value = [self parseExpression];
		if (_running)
			[_variables setObject: value forKey: [name.text lowercaseString]];
		return value;
	}
	if ([self accept: @"close access"])
	{
		id file = [self parsePrimary];
		if (_running)
			[self closeFile: file];
		return nil;
	}
	if ([self accept: @"write"])
	{
		id value = [self parsePrimary];
		[self expect: @"to"];
		id file = [self parsePrimary];
		NSString *code = [self parseOptionalType];
		if (_running)
			[self write: value toFile: file as: code];
		return nil;
	}
	[self accept: @"get"];
	return [self parseExpression];
}

- (id) interpretLines: (NSArray *) lines running: (BOOL) running
{
	id result = nil;

	_running = running;
	for (NSString *line in lines)
	{
		[_tokens release];
		_tokens = [tokenize(line) retain];
		_position = 0;
		if ([self token].kind == TokenEnd)
			continue;

		BOOL returning = [self accept: @"return"];
		if (returning && [self token].kind == TokenEnd)
			result = nil;
		else
			result = returning ? [self parseExpression] : [self parseStatement];
		if ([self token].kind != TokenEnd)
			[self failExpecting: @"end of line"];
		if (returning && running)
			break;
	}
	return result;
}

@end

#pragma mark - Output

static NSString *describe(id value, BOOL source)
{
	if ([value isKindOfClass: [TypedData class]])
	{
		TypedData *typed = value;
		const unsigned char *bytes = [typed.data bytes];
		NSUInteger length = [typed.data length];
		static const char digits[] = "0123456789ABCDEF";
		NSMutableData *hex = [NSMutableData dataWithLength: length * 2];
		char *out = [hex mutableBytes];

		for (NSUInteger i = 0; i < length; i++)
		{
			out[i * 2] = digits[bytes[i] >> 4];
			out[i * 2 + 1] = digits[bytes[i] & 15];
		}
		NSString *string = [[[NSString alloc] initWithData: hex encoding: NSASCIIStringEncoding] autorelease];
		return [NSString stringWithFormat: @"\u00abdata %@%@\u00bb", typed.code, string];
	}
	if ([value isKindOfClass: [NSURL class]])
	{
		NSString *path = [(NSString *) CFURLCopyFileSystemPath((CFURLRef) value, kCFURLHFSPathStyle) autorelease];
		return [NSString stringWithFormat: source ? @"file \"%@\"" : @"file %@", path];
	}
	if ([value isKindOfClass: [NSNumber class]])
		return [value stringValue];
	if (source)
	{
		NSString *text = [value stringByReplacingOccurrencesOfString: @"\\" withString: @"\\\\"];
		text = [text stringByReplacingOccurrencesOfString: @"\"" withString: @"\\\""];
		return [NSString stringWithFormat: @"\"%@\"", text];
	}
	return value;
}

static void usage(void)
{
	fprintf(stderr, "usage: osascript [-l AppleScript] [-e script] [-s {ehos}] [programfile]\n");
	exit(2);
}

static NSString *readSource(const char *path)
{
	NSData *data;

	if (path == NULL || strcmp(path, "-") == 0)
		data = [[NSFileHandle fileHandleWithStandardInput] readDataToEndOfFile];
	else
		data = [NSData dataWithContentsOfFile: [NSString stringWithUTF8String: path]];
	if (data == nil)
	{
		fprintf(stderr, "osascript: %s: No such file or directory\n", path);
		exit(1);
	}
	NSString *source = [[[NSString alloc] initWithData: data encoding: NSUTF8StringEncoding] autorelease];
	if (source == nil || [source hasPrefix: @"Fasd"])
	{
		fprintf(stderr, "osascript: compiled scripts aren't supported by Darling's osascript\n");
		exit(1);
	}
	return source;
}

int main(int argc, char *argv[])
{
	NSAutoreleasePool *pool = [NSAutoreleasePool new];
	NSMutableArray *parts = [NSMutableArray array];
	BOOL source = NO, errorsToOutput = NO;
	int option, status = 0;

	while ((option = getopt(argc, argv, "e:l:s:")) != -1)
	{
		switch (option)
		{
			case 'e':
			{
				NSString *part = [NSString stringWithUTF8String: optarg];
				if (part == nil)
				{
					fprintf(stderr, "osascript: the script isn't valid UTF-8\n");
					return 1;
				}
				[parts addObject: part];
				break;
			}
			case 'l':
				if (strcasecmp(optarg, "AppleScript") != 0)
				{
					fprintf(stderr, "osascript: no such component \"%s\".\n", optarg);
					return 1;
				}
				break;
			case 's':
				for (const char *flag = optarg; *flag != '\0'; flag++)
				{
					if (*flag == 'h' || *flag == 's')
						source = *flag == 's';
					else if (*flag == 'e' || *flag == 'o')
						errorsToOutput = *flag == 'o';
					else
						usage();
				}
				break;
			default:
				usage();
		}
	}
	if ([parts count] == 0)
		[parts addObject: readSource(optind < argc ? argv[optind] : NULL)];

	NSArray *lines = [[parts componentsJoinedByString: @"\n"]
		componentsSeparatedByCharactersInSet: [NSCharacterSet newlineCharacterSet]];
	Interpreter *interpreter = [[[Interpreter alloc] init] autorelease];
	BOOL running = NO;

	@try
	{
		[interpreter interpretLines: lines running: NO];
		running = YES;
		id result = [interpreter interpretLines: lines running: YES];
		if (result != nil)
		{
			NSString *output = [describe(result, source) stringByAppendingString: @"\n"];
			[[NSFileHandle fileHandleWithStandardOutput] writeData: [output dataUsingEncoding: NSUTF8StringEncoding]];
		}
	}
	@catch (NSException *exception)
	{
		if (![[exception name] isEqual: ScriptError])
			@throw;
		fprintf(errorsToOutput ? stdout : stderr, "%s error: %s (%d)\n", running ? "execution" : "syntax",
			[[exception reason] UTF8String], [[[exception userInfo] objectForKey: @"number"] intValue]);
		status = 1;
	}
	[pool drain];
	return status;
}
