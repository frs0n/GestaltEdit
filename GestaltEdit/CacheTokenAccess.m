#import <TargetConditionals.h>
#if TARGET_OS_WATCH
#import <TargetConditionals.h>
#if !TARGET_OS_WATCH
#import "GXHotd0gAccess.h"
#endif
// SPDX-License-Identifier: GPL-3.0-only
//
//  CacheTokenAccess.m
//  Splork

#import "CacheTokenAccess.h"
#import "Hotd0gShim.h"
#import "GestaltAppGroupResolver.h"
#import "GestaltCacheLease.h"

#import <dlfcn.h>
#import <errno.h>
#import <pthread.h>
#import <stdarg.h>
#import <stdatomic.h>
#import <stdio.h>
#import <string.h>
#import <sys/stat.h>
#import <time.h>
#import <unistd.h>
#import <xpc/xpc.h>

static NSString *const kMGContainer =
    @"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache";
static NSString *const kMGCaches =
    @"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches";
static NSString *const kMGPlist =
    @"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist";
static NSString *const kMGAppGroupParent =
    @"/private/var/mobile/Containers/Shared/AppGroup";
static NSString *const kMGRemoteKey = @"h63QSdBCiT/z0WU6rdQv6Q";

static void MLog(NSMutableArray<NSString *> *lines, NSString *format, ...) NS_FORMAT_FUNCTION(2, 3);
static void MLog(NSMutableArray<NSString *> *lines, NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NSString *line = [[NSString alloc] initWithFormat:format arguments:arguments];
    va_end(arguments);
    NSLog(@"[cache] %@", line);
    fprintf(stdout, "[cache] %s\n", line.UTF8String ?: "");
    fflush(stdout);
    [lines addObject:line];
}

typedef struct {
    void *(*q_create)(void);
    void (*q_free)(void *);
    void (*set_class)(void *, uint64_t);
    void (*set_groups)(void *, xpc_object_t);
    void (*set_flags)(void *, uint64_t);
    void (*set_part)(void *, uint64_t);
    int (*q_iter)(void *, id);
    char *(*c_tok)(void *);
    const char *(*o_path)(void *);
    int64_t (*consume)(const char *);
    int (*release)(int64_t);
} MGAPI;

static MGAPI gAPI;
static BOOL gAPILoaded;
static NSLock *gAcquireLock;

static NSLock *MGLock(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{ gAcquireLock = [NSLock new]; });
    return gAcquireLock;
}

static BOOL MGLoadAPI(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        memset(&gAPI, 0, sizeof(gAPI));
        void *library = dlopen("/usr/lib/system/libsystem_containermanager.dylib", RTLD_NOW | RTLD_LOCAL);
        if (library) {
            gAPI.q_create = dlsym(library, "container_query_create");
            gAPI.q_free = dlsym(library, "container_query_free");
            gAPI.set_class = dlsym(library, "container_query_set_class");
            gAPI.set_groups = dlsym(library, "container_query_set_group_identifiers");
            gAPI.set_flags = dlsym(library, "container_query_operation_set_flags");
            gAPI.set_part = dlsym(library, "container_query_operation_set_part");
            gAPI.q_iter = dlsym(library, "container_query_iterate_results_sync");
            gAPI.c_tok = dlsym(library, "container_copy_sandbox_token");
            gAPI.o_path = dlsym(library, "container_object_get_path");
        }
        gAPI.consume = dlsym(RTLD_DEFAULT, "sandbox_extension_consume");
        gAPI.release = dlsym(RTLD_DEFAULT, "sandbox_extension_release");
        gAPILoaded = gAPI.q_create && gAPI.q_free && gAPI.set_class && gAPI.set_groups &&
                     gAPI.set_flags && gAPI.set_part && gAPI.q_iter && gAPI.c_tok &&
                     gAPI.o_path && gAPI.consume && gAPI.release;
    });
    return gAPILoaded;
}

static double MGNowUs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec / 1e3;
}

static xpc_object_t MGXPCArray(NSArray<NSString *> *groups) {
    xpc_object_t array = xpc_array_create(NULL, 0);
    for (NSString *group in groups) {
        xpc_array_append_value(array, xpc_string_create(group.UTF8String));
    }
    return array;
}

static NSString *MGTokenPath(NSString *token) {
    for (NSString *piece in [token componentsSeparatedByString:@";"]) {
        if ([piece hasPrefix:@"/"]) return piece;
    }
    return @"";
}

static NSArray<NSString *> *MGQuery(NSString *group, uint64_t part, uint64_t flags,
                                    NSArray<NSString *> * _Nullable * _Nullable tokensOut) {
    if (!MGLoadAPI()) return @[];
    void *query = gAPI.q_create();
    if (!query) return @[];
    gAPI.set_class(query, 7);
    gAPI.set_groups(query, MGXPCArray(@[group]));
    gAPI.set_part(query, part);
    gAPI.set_flags(query, flags);
    NSMutableArray<NSString *> *paths = [NSMutableArray array];
    NSMutableArray<NSString *> *tokens = [NSMutableArray array];
    gAPI.q_iter(query, ^int(void *object) {
        const char *path = gAPI.o_path ? gAPI.o_path(object) : NULL;
        [paths addObject:path ? [NSString stringWithUTF8String:path] : @""];
        char *token = gAPI.c_tok ? gAPI.c_tok(object) : NULL;
        if (token) {
            [tokens addObject:[NSString stringWithUTF8String:token]];
            free(token);
        } else {
            [tokens addObject:@""];
        }
        return 1;
    });
    gAPI.q_free(query);
    if (tokensOut) *tokensOut = [tokens copy];
    return [paths copy];
}

static NSString * _Nullable MGContainerPath(NSString *group) {
    NSArray<NSString *> *paths = MGQuery(group, 0, 0x900000001ULL, nil);
    NSString *path = paths.count ? paths.firstObject : nil;
    if (!path.length) {
        path = [NSFileManager.defaultManager containerURLForSecurityApplicationGroupIdentifier:group].path;
    }
    return path.length ? path : nil;
}

static NSArray<NSString *> *MGUsableAppGroups(void) {
    return [GestaltAppGroupResolver usableAppGroups];
}

static BOOL MGTestParentWrite(NSMutableArray<NSString *> *lines) {
    NSString *test = [kMGAppGroupParent stringByAppendingPathComponent:
                      [NSString stringWithFormat:@".gestaltedit-perm-%@", NSUUID.UUID.UUIDString]];
    errno = 0;
    int result = symlink("/private/tmp", test.fileSystemRepresentation);
    int code = errno;
    if (result == 0) unlink(test.fileSystemRepresentation);
    MLog(lines, @"parentWrite symlink=%d errno=%d", result == 0 ? 0 : code, code);
    return result == 0;
}

#pragma mark - race query thread

static NSString *gRaceGroup;
static uint64_t gRaceFlags;
static _Atomic int gRaceGo;
static BOOL gRestorationFailed;
static volatile double gRaceStart;
static volatile double gRaceEnd;
static NSArray<NSString *> *gRacePaths;
static NSArray<NSString *> *gRaceTokens;
static int gRaceCount;

static void *MGQueryThread(void *argument) {
    (void)argument;
    @autoreleasepool {
        NSMutableArray<NSString *> *paths = [NSMutableArray array];
        NSMutableArray<NSString *> *tokens = [NSMutableArray array];
        void *query = gAPI.q_create();
        if (!query) {
            gRacePaths = @[];
            gRaceTokens = @[];
            gRaceCount = 0;
            atomic_store(&gRaceGo, -1);
            return NULL;
        }
        gAPI.set_class(query, 7);
        gAPI.set_groups(query, MGXPCArray(@[gRaceGroup]));
        gAPI.set_part(query, 3);
        gAPI.set_flags(query, gRaceFlags);
        gRaceStart = MGNowUs();
        atomic_store(&gRaceGo, 1);
        gAPI.q_iter(query, ^int(void *object) {
            const char *path = gAPI.o_path ? gAPI.o_path(object) : NULL;
            [paths addObject:path ? [NSString stringWithUTF8String:path] : @""];
            char *token = gAPI.c_tok ? gAPI.c_tok(object) : NULL;
            if (token) {
                [tokens addObject:[NSString stringWithUTF8String:token]];
                free(token);
            } else {
                [tokens addObject:@""];
            }
            return 1;
        });
        gRaceEnd = MGNowUs();
        gRacePaths = [paths copy];
        gRaceTokens = [tokens copy];
        gRaceCount = (int)paths.count;
        gAPI.q_free(query);
    }
    return NULL;
}

static int64_t MGRaceTokenForGroup(NSString *group, NSMutableArray<NSString *> *lines,
                                   NSMutableDictionary<NSString *, id> *info) {
    NSString *container = MGContainerPath(group);
    MLog(lines, @"race group=%@ P=%@", group, container ?: @"-");
    if (!container.length) return -1;
    const uint64_t flags = 0xA300000000ULL; // includePath|includeInfo|includeCreator|type3
    for (int attempt = 0; attempt < 120; attempt++) {
        if (!container.length) {
            container = MGContainerPath(group);
            if (!container.length) break;
        }
        int delay = attempt * 2 + (int)arc4random_uniform(2);
        NSString *symbolic = [kMGAppGroupParent stringByAppendingPathComponent:
                              [NSString stringWithFormat:@".gestaltedit-sw-%@", NSUUID.UUID.UUIDString]];
        NSString *temporary = [kMGAppGroupParent stringByAppendingPathComponent:
                               [NSString stringWithFormat:@".gestaltedit-tp-%@", NSUUID.UUID.UUIDString]];
        if (symlink(kMGContainer.fileSystemRepresentation, symbolic.fileSystemRepresentation) != 0) {
            MLog(lines, @"race attempt%d symlink failed errno=%d", attempt, errno);
            break;
        }
        struct stat linkIdentity;
        if (lstat(symbolic.fileSystemRepresentation, &linkIdentity) != 0) {
            unlink(symbolic.fileSystemRepresentation);
            break;
        }
        gRaceGroup = group;
        gRaceFlags = flags;
        atomic_store(&gRaceGo, 0);
        gRaceStart = 0;
        gRaceEnd = 0;
        gRacePaths = nil;
        gRaceTokens = nil;
        gRaceCount = -1;
        pthread_t thread;
        if (pthread_create(&thread, NULL, MGQueryThread, NULL) != 0) {
            MLog(lines, @"race attempt%d pthread_create failed", attempt);
            unlink(symbolic.fileSystemRepresentation);
            break;
        }
        while (atomic_load(&gRaceGo) == 0) usleep(50);
        if (atomic_load(&gRaceGo) < 0) {
            pthread_join(thread, NULL);
            unlink(symbolic.fileSystemRepresentation);
            MLog(lines, @"race query could not be created");
            break;
        }
        double deadline = gRaceStart + delay;
        while (MGNowUs() < deadline) {}
        errno = 0;
        int moved = renamex_np(container.fileSystemRepresentation, temporary.fileSystemRepresentation, RENAME_EXCL);
        int movedError = errno;
        int linked = -1;
        int linkError = 0;
        if (moved == 0) {
            errno = 0;
            linked = renamex_np(symbolic.fileSystemRepresentation, container.fileSystemRepresentation, RENAME_EXCL);
            linkError = errno;
        }
        pthread_join(thread, NULL);
        BOOL restored = YES;
        if (linked == 0) {
            struct stat currentLink;
            if (lstat(container.fileSystemRepresentation, &currentLink) != 0 ||
                !S_ISLNK(currentLink.st_mode) || currentLink.st_dev != linkIdentity.st_dev ||
                currentLink.st_ino != linkIdentity.st_ino) {
                restored = NO;
            } else if (renamex_np(container.fileSystemRepresentation, symbolic.fileSystemRepresentation, RENAME_EXCL) != 0 ||
                renamex_np(temporary.fileSystemRepresentation, container.fileSystemRepresentation, RENAME_EXCL) != 0)
                restored = NO;
        } else if (moved == 0 && renamex_np(temporary.fileSystemRepresentation, container.fileSystemRepresentation, RENAME_EXCL) != 0) {
            restored = NO;
        }
        if (!restored) {
            gRestorationFailed = YES;
            MLog(lines, @"App Group restoration failed; original container preserved at %@ (errno=%d)", temporary, errno);
            return -1;
        }
        unlink(symbolic.fileSystemRepresentation);

        NSArray<NSString *> *paths = gRacePaths ?: @[];
        NSArray<NSString *> *tokens = gRaceTokens ?: @[];
        int count = gRaceCount;
        double duration = gRaceEnd - gRaceStart;
        int found = 0;
        NSString *mgToken = nil;
        NSString *prefix = [container stringByAppendingString:@"/"];
        for (NSUInteger index = 0; index < paths.count; index++) {
            NSString *path = paths[index];
            NSString *token = index < tokens.count ? tokens[index] : @"";
            if ([path isEqualToString:container] || [path hasPrefix:prefix]) found = 1;
            if ([token rangeOfString:@"systemgroup.com.apple.mobilegestaltcache"].location != NSNotFound) {
                mgToken = token;
            }
        }
        MLog(lines, @"race attempt%d D=%d dur=%.0fus cnt=%d found=%d r1=%d(e%d) r2=%d(e%d)",
             attempt, delay, duration, count, found, moved, movedError, linked, linkError);
        if (mgToken.length) {
            NSString *tokenPath = MGTokenPath(mgToken);
            MLog(lines, @"race token path=%@", tokenPath);
            if (![tokenPath hasPrefix:kMGCaches]) {
                MLog(lines, @"race token path mismatch");
                continue;
            }
            int64_t handle = gAPI.consume(mgToken.UTF8String);
            if (handle >= 0) {
                info[@"raceWin"] = @YES;
                info[@"attempts"] = @(attempt + 1);
                info[@"raceDelay"] = @(delay);
                return handle;
            }
            MLog(lines, @"race consume failed handle=%lld errno=%d", (long long)handle, errno);
            return -1;
        }
        if (!found || count < 1) {
            MLog(lines, @"race query lost the App Group; stopping to preserve its container");
            break;
        }
    }
    return -1;
}

static int64_t MGLegacyTokenForGroup(NSString *group, NSMutableArray<NSString *> *lines,
                                     NSMutableDictionary<NSString *, id> *info) {
    NSString *container = MGContainerPath(group);
    if (!container.length) return -1;
    NSURL *groupRoot = [NSURL fileURLWithPath:container isDirectory:YES];
    __block NSArray<NSString *> *tokens = nil;
    __block NSArray<NSString *> *paths = nil;
    int64_t ignored = -1;
    NSError *leaseError = nil;
    BOOL restored = GestaltWithCacheLink(groupRoot, kMGCaches, ^int64_t {
        paths = MGQuery(group, 3, 0x8100000000ULL, &tokens);
        return 0;
    }, &ignored, &leaseError);
    if (!restored) {
        if ([leaseError.userInfo[@"GestaltCacheRestorationFailed"] boolValue]) gRestorationFailed = YES;
        MLog(lines, @"legacy cache setup or restoration failed: %@", leaseError);
        return -1;
    }
    NSString *token = (tokens.count && tokens.firstObject.length) ? tokens.firstObject : nil;
    MLog(lines, @"legacy query group=%@ count=%lu token=%d", group,
         (unsigned long)paths.count, token ? 1 : 0);
    if (!token.length) return -1;
    NSString *tokenPath = MGTokenPath(token);
    if (![tokenPath hasPrefix:kMGCaches]) {
        MLog(lines, @"legacy token path mismatch: %@", tokenPath);
        return -1;
    }
    int64_t handle = gAPI.consume(token.UTF8String);
    if (handle < 0) {
        MLog(lines, @"legacy consume failed handle=%lld errno=%d", (long long)handle, errno);
        return -1;
    }
    info[@"legacyWin"] = @YES;
    return handle;
}

/// Returns a consumed MobileGestalt Caches scope handle or -1. Caller releases it.
static int64_t MAAcquireToken(NSMutableArray<NSString *> *lines, NSMutableDictionary<NSString *, id> *info) {
    if (gRestorationFailed) {
        MLog(lines, @"A previous App Group restoration failed; access attempts are disabled for this process.");
        return -1;
    }
    if (!MGLoadAPI()) {
        MLog(lines, @"container manager symbols unavailable");
        return -1;
    }
    NSArray<NSString *> *groups = MGUsableAppGroups();
    info[@"groups"] = groups;
    NSOperatingSystemVersion os = NSProcessInfo.processInfo.operatingSystemVersion;
    BOOL needRace = (os.majorVersion > 27) || (os.majorVersion == 27 && os.minorVersion >= 3);
    info[@"os"] = [NSString stringWithFormat:@"%ld.%ld.%ld", (long)os.majorVersion, (long)os.minorVersion, (long)os.patchVersion];
    info[@"mode"] = needRace ? @"race" : @"legacy";
    MLog(lines, @"unified cache: os=%@ mode=%@ groups=%@", info[@"os"], info[@"mode"],
         groups.count ? [groups componentsJoinedByString:@","] : @"-");
    if (!groups.count) {
        MLog(lines, @"no usable signed App Group (sign with an App Group entitlement)");
        return -1;
    }
    NSString *group = groups.firstObject;
    info[@"group"] = group;

    BOOL canRace = NO;
    int64_t parentHandle = -1;
    if (needRace) {
        if (!MGTestParentWrite(lines)) {
            #if !TARGET_OS_WATCH
            [GXHotd0gAccess reset];
            parentHandle = [GXHotd0gAccess acquirePath:kMGAppGroupParent];
            NSDictionary *grant = @{ @"ok": @(parentHandle >= 0), @"error": [GXHotd0gAccess descriptionForError:parentHandle] ?: @"-" };
#else
            NSDictionary *grant = hd_photos_grant(kMGAppGroupParent);
#endif
            BOOL ok = [grant[@"ok"] boolValue];
            info[@"parentGrant"] = @(ok);
            MLog(lines, @"hotd0g parent grant ok=%d token=%@ url=%@ error=%@", ok,
                 grant[@"tokenClass"] ?: @"-", grant[@"url"] ?: @"-", grant[@"error"] ?: @"-");
        }
        canRace = MGTestParentWrite(lines);
    }
    info[@"canRace"] = @(canRace);

    int64_t handle = -1;
    if (needRace && canRace) {
        for (NSString *candidate in groups) {
            handle = MGRaceTokenForGroup(candidate, lines, info);
            if (handle >= 0 || gRestorationFailed) break;
        }
    }
    if (parentHandle >= 0 && gAPI.release) gAPI.release(parentHandle);
    if (handle < 0 && !gRestorationFailed) {
        for (NSString *candidate in groups) {
            handle = MGLegacyTokenForGroup(candidate, lines, info);
            if (handle >= 0 || gRestorationFailed) break;
        }
    }
    if (handle < 0) {
        MLog(lines, @"MobileGestalt token acquisition failed");
        return -1;
    }
    BOOL writable = access(kMGCaches.fileSystemRepresentation, W_OK) == 0;
    info[@"cachesWritable"] = @(writable);
    MLog(lines, @"granted handle=%lld cachesWritable=%d", (long long)handle, writable);
    return handle;
}

static void MGRelease(int64_t handle) {
    if (handle >= 0 && gAPI.release) gAPI.release(handle);
}

int64_t splork_acquire(NSString **message) {
    [MGLock() lock];
    NSMutableArray *lines = [NSMutableArray array];
    int64_t handle = MAAcquireToken(lines, [NSMutableDictionary dictionary]);
    if (message) *message = [lines componentsJoinedByString:@"\n"];
    [MGLock() unlock];
    return handle;
}

void splork_release(int64_t handle) { MGRelease(handle); }


#if !TARGET_OS_WATCH
#import "GXHotd0gAccess.inc"
#endif

#else
// SPDX-License-Identifier: GPL-3.0-only
#import "CacheTokenAccess.h"
#import "GXMGTokenAccess.h"
#import <dlfcn.h>
#import "GXHotd0gAccess.inc"
#import "GXMGTokenAccess.inc"

int64_t splork_acquire(NSString **message) {
    int64_t handle = [GXMGTokenAccess acquireForPath:@"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches" route:GXAccessRouteAuto];
    if (message) {
        NSDictionary *details = [GXMGTokenAccess diagnostics];
        *message = handle >= 0 ? nil : [NSString stringWithFormat:@"%@\n%@", [GXMGTokenAccess descriptionForError:handle], details ?: @{}];
    }
    return handle;
}
void splork_release(int64_t handle) {
    if (handle < 0) return;
    int (*releaseToken)(int64_t) = dlsym(RTLD_DEFAULT, "sandbox_extension_release");
    if (releaseToken) releaseToken(handle);
}

#endif
