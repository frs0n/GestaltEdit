// SPDX-License-Identifier: GPL-3.0-only
//
//  GXMGTokenAccess.m
//  GestaltEdit

#import "GXMGTokenAccess.h"
#import "GXCacheDirectory.h"
#import "GXEntitlementsReader.h"
#import "GXHotd0gAccess.h"

#import <dlfcn.h>
#import <errno.h>
#import <pthread.h>
#import <stdarg.h>
#import <string.h>
#import <sys/stat.h>
#import <time.h>
#import <unistd.h>
#import <xpc/xpc.h>

static NSString *const GXMGSystemGroupContainer =
    @"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache";
static NSString *const GXMGSystemGroupCaches =
    @"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches";
static NSString *const GXMGAppGroupParent =
    @"/private/var/mobile/Containers/Shared/AppGroup";

static NSString *gMGLogTag = @"mgcache";

static void GXMLog(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
static void GXMLog(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NSString *line = [[NSString alloc] initWithFormat:format arguments:arguments];
    va_end(arguments);
    NSString *tagged = [NSString stringWithFormat:@"[%@] %@", gMGLogTag, line];
    NSLog(@"%@", tagged);
    {
        NSString *documents = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
        if (documents.length) {
            NSString *path = [documents stringByAppendingPathComponent:@"gestaltedit-access.log"];
            NSString *payload = [tagged stringByAppendingString:@"\n"];
            NSFileHandle *handle = [NSFileHandle fileHandleForWritingAtPath:path];
            if (handle) {
                [handle seekToEndOfFile];
                [handle writeData:[payload dataUsingEncoding:NSUTF8StringEncoding]];
                [handle closeFile];
            } else {
                [payload writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil];
            }
        }
    }
    [[NSNotificationCenter defaultCenter] postNotificationName:@"GestaltEdit.worse_query.log"
                                                       object:nil
                                                     userInfo:@{@"message": tagged}];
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
} GXMGAPI;

static GXMGAPI gMGAPI;
static BOOL gMGAPILoaded;
static NSLock *gMGAcquireLock;
static NSMutableDictionary<NSString *, id> *gMGLastDiagnostics;

static NSLock *GXMLock(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{ gMGAcquireLock = [NSLock new]; });
    return gMGAcquireLock;
}

static BOOL GXMGLoadAPI(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        memset(&gMGAPI, 0, sizeof(gMGAPI));
        void *library = dlopen("/usr/lib/system/libsystem_containermanager.dylib", RTLD_NOW | RTLD_LOCAL);
        if (library) {
            gMGAPI.q_create = dlsym(library, "container_query_create");
            gMGAPI.q_free = dlsym(library, "container_query_free");
            gMGAPI.set_class = dlsym(library, "container_query_set_class");
            gMGAPI.set_groups = dlsym(library, "container_query_set_group_identifiers");
            gMGAPI.set_flags = dlsym(library, "container_query_operation_set_flags");
            gMGAPI.set_part = dlsym(library, "container_query_operation_set_part");
            gMGAPI.q_iter = dlsym(library, "container_query_iterate_results_sync");
            gMGAPI.c_tok = dlsym(library, "container_copy_sandbox_token");
            gMGAPI.o_path = dlsym(library, "container_object_get_path");
        }
        gMGAPI.consume = dlsym(RTLD_DEFAULT, "sandbox_extension_consume");
        gMGAPI.release = dlsym(RTLD_DEFAULT, "sandbox_extension_release");
        gMGAPILoaded = gMGAPI.q_create && gMGAPI.q_free && gMGAPI.set_class &&
                       gMGAPI.set_groups && gMGAPI.set_flags && gMGAPI.set_part &&
                       gMGAPI.q_iter && gMGAPI.c_tok && gMGAPI.o_path && gMGAPI.consume;
    });
    return gMGAPILoaded;
}

static double GXMGNowUs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec / 1e3;
}

static xpc_object_t GXMGXPCArray(NSArray<NSString *> *groups) {
    xpc_object_t array = xpc_array_create(NULL, 0);
    for (NSString *group in groups) {
        xpc_array_append_value(array, xpc_string_create(group.UTF8String));
    }
    return array;
}

static NSString *GXMGTokenPath(NSString *token) {
    if (![token isKindOfClass:NSString.class]) return @"";
    for (NSString *piece in [token componentsSeparatedByString:@";"]) {
        if ([piece hasPrefix:@"/"]) return piece;
    }
    return @"";
}

static NSArray<NSString *> *GXMGQuery(NSString *group, uint64_t part, uint64_t flags,
                                      NSArray<NSString *> * _Nullable * _Nullable tokensOut) {
    if (!GXMGLoadAPI()) return @[];
    void *query = gMGAPI.q_create();
    if (!query) return @[];
    gMGAPI.set_class(query, 7);
    gMGAPI.set_groups(query, GXMGXPCArray(@[group]));
    gMGAPI.set_part(query, part);
    gMGAPI.set_flags(query, flags);
    NSMutableArray<NSString *> *paths = [NSMutableArray array];
    NSMutableArray<NSString *> *tokens = [NSMutableArray array];
    gMGAPI.q_iter(query, ^int(void *object) {
        const char *path = gMGAPI.o_path ? gMGAPI.o_path(object) : NULL;
        [paths addObject:path ? [NSString stringWithUTF8String:path] : @""];
        char *token = gMGAPI.c_tok ? gMGAPI.c_tok(object) : NULL;
        if (token) {
            [tokens addObject:[NSString stringWithUTF8String:token]];
            free(token);
        } else {
            [tokens addObject:@""];
        }
        return 1;
    });
    gMGAPI.q_free(query);
    if (tokensOut) *tokensOut = [tokens copy];
    return [paths copy];
}

static NSString *GXMGCanonicalPath(NSString * _Nullable path) {
    if (![path isKindOfClass:NSString.class] || !path.length) return @"";
    NSString *p = [path stringByStandardizingPath];
    while (p.length > 1 && [p hasSuffix:@"/"]) p = [p substringToIndex:p.length - 1];
    if ([p hasPrefix:@"/var/"]) p = [@"/private" stringByAppendingString:p];
    return p;
}

static NSString * _Nullable GXMGExistingContainerPathForGroup(NSString *group) {
    NSArray<NSString *> *paths = GXMGQuery(group, 0, 0x900000000ULL, nil); // lookup without creating
    NSString *path = paths.count ? paths.firstObject : nil;
    return path.length ? path : nil;
}

static NSString * _Nullable GXMGContainerPathForGroup(NSString *group) {
    NSArray<NSString *> *paths = GXMGQuery(group, 0, 0x900000001ULL, nil); // createIfNecessary
    NSString *path = paths.count ? paths.firstObject : nil;
    if (!path.length) {
        NSURL *url = [NSFileManager.defaultManager containerURLForSecurityApplicationGroupIdentifier:group];
        path = url.path;
    }
    return path.length ? path : nil;
}

static BOOL GXMGPlistContainsHostCertKeys(NSString *plistPath) {
    if (!plistPath.length) return NO;
    NSDictionary *dict = [NSDictionary dictionaryWithContentsOfFile:plistPath];
    if (![dict isKindOfClass:NSDictionary.class]) return NO;
    return dict[@"LCCertificateData"] != nil ||
           dict[@"LCCertificatePassword"] != nil ||
           dict[@"LCCertificateUpdateDate"] != nil;
}

static BOOL GXMGMergeDirectoryContents(NSString *sourceDir, NSString *destDir) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSError *listError = nil;
    NSArray<NSString *> *entries = [fm contentsOfDirectoryAtPath:sourceDir error:&listError];
    if (!entries) return NO;
    BOOL allMoved = YES;
    for (NSString *name in entries) {
        if ([name isEqualToString:@".com.apple.mobile_container_manager.metadata.plist"]) continue;
        if ([name hasPrefix:@".GestaltEdit-Caches-"]) continue;
        NSString *src = [sourceDir stringByAppendingPathComponent:name];
        NSString *dst = [destDir stringByAppendingPathComponent:name];
        struct stat srcSt, dstSt;
        if (lstat(src.fileSystemRepresentation, &srcSt) != 0) continue;
        if (lstat(dst.fileSystemRepresentation, &dstSt) == 0) {
            if (S_ISDIR(srcSt.st_mode) && S_ISDIR(dstSt.st_mode)) {
                if (!GXMGMergeDirectoryContents(src, dst)) allMoved = NO;
                continue;
            }
            if (S_ISDIR(dstSt.st_mode)) {
                if (![fm removeItemAtPath:dst error:nil]) {
                    allMoved = NO;
                    continue;
                }
            } else {
                unlink(dst.fileSystemRepresentation);
            }
        }
        if (rename(src.fileSystemRepresentation, dst.fileSystemRepresentation) != 0) {
            NSError *moveError = nil;
            if (![fm moveItemAtPath:src toPath:dst error:&moveError]) {
                GXMLog(@"restore move failed %@ -> %@: %@", src, dst, moveError.localizedDescription ?: @"unknown");
                allMoved = NO;
            }
        }
    }
    return allMoved;
}

static NSString *GXMGSwapBackupPath(NSString *containerPath) {
    if (!containerPath.length) return @"";
    return [GXMGAppGroupParent stringByAppendingPathComponent:
            [NSString stringWithFormat:@".gx_swap_backup_%@", containerPath.lastPathComponent]];
}

/// Restore an interrupted container-root swap. The backup is moved back when
/// the container is missing or still a symlink; if container manager recreated
/// the directory, merge the original contents back without touching metadata.
static BOOL GXMGRestoreSwapBackupInternal(NSString *containerPath, BOOL logRestore) {
    if (!containerPath.length) return YES;
    NSString *backup = GXMGSwapBackupPath(containerPath);
    struct stat backupSt, containerSt;
    if (lstat(backup.fileSystemRepresentation, &backupSt) != 0) return YES;
    if (!S_ISDIR(backupSt.st_mode)) {
        GXMLog(@"swap backup is not a directory: %@", backup);
        return NO;
    }
    BOOL exists = lstat(containerPath.fileSystemRepresentation, &containerSt) == 0;
    if (exists && S_ISLNK(containerSt.st_mode)) {
        if (unlink(containerPath.fileSystemRepresentation) != 0) {
            GXMLog(@"swap recovery unlink failed %@ errno=%d", containerPath, errno);
            return NO;
        }
        exists = NO;
    }
    if (!exists) {
        if (rename(backup.fileSystemRepresentation, containerPath.fileSystemRepresentation) == 0) {
            if (logRestore) GXMLog(@"swap recovery restored %@", containerPath);
            return YES;
        }
        NSError *moveError = nil;
        if ([[NSFileManager defaultManager] moveItemAtPath:backup toPath:containerPath error:&moveError]) {
            if (logRestore) GXMLog(@"swap recovery moved backup to %@", containerPath);
            return YES;
        }
        GXMLog(@"swap recovery restore failed %@ -> %@: %@", backup, containerPath,
               moveError.localizedDescription ?: @"unknown");
        return NO;
    }
    if (!S_ISDIR(containerSt.st_mode)) {
        GXMLog(@"swap recovery target is not a directory: %@", containerPath);
        return NO;
    }
    BOOL merged = GXMGMergeDirectoryContents(backup, containerPath);
    if (!merged) {
        GXMLog(@"swap recovery merge failed %@ -> %@", backup, containerPath);
        return NO;
    }
    [[NSFileManager defaultManager] removeItemAtPath:backup error:nil];
    if (logRestore) GXMLog(@"swap recovery merged backup into %@", containerPath);
    return YES;
}

static BOOL GXMGRestoreSwapBackup(NSString *containerPath) {
    return GXMGRestoreSwapBackupInternal(containerPath, YES);
}

static BOOL GXMGRestoreSwapBackupQuiet(NSString *containerPath) {
    return GXMGRestoreSwapBackupInternal(containerPath, NO);
}

/// Scan the App Group parent for leftovers from an interrupted race (process
/// killed between rename and restore). Requires parent write access.
static void GXMGRecoverPendingSwapBackups(void) {
    NSError *listError = nil;
    NSArray<NSString *> *entries = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:GXMGAppGroupParent error:&listError];
    if (!entries) {
        GXMLog(@"swap recovery scan skipped: %@", listError.localizedDescription ?: @"unavailable");
        return;
    }
    NSUInteger recovered = 0;
    for (NSString *name in entries) {
        @autoreleasepool {
            NSString *full = [GXMGAppGroupParent stringByAppendingPathComponent:name];
            if ([name hasPrefix:@".gx_swap_backup_"]) {
                NSString *containerName = [name substringFromIndex:[@".gx_swap_backup_" length]];
                if (!containerName.length || [containerName containsString:@"/"]) continue;
                NSString *container = [GXMGAppGroupParent stringByAppendingPathComponent:containerName];
                if (GXMGRestoreSwapBackup(container)) recovered++;
            } else if ([name hasPrefix:@".gx_sw_"]) {
                struct stat st;
                if (lstat(full.fileSystemRepresentation, &st) == 0 && S_ISLNK(st.st_mode)) {
                    unlink(full.fileSystemRepresentation);
                }
            }
        }
    }
    if (recovered) GXMLog(@"swap recovery restored %lu container(s)", (unsigned long)recovered);
}

/// Recover the Caches directory if a previous legacy swap left a symlink or
/// moved the original Caches aside. The original backup is preferred over
/// creating a fresh empty directory.
static void GXMGRecoverStaleCachesBackup(NSString *containerPath) {
    if (!containerPath.length) return;
    NSString *library = [containerPath stringByAppendingPathComponent:@"Library"];
    NSString *caches = [library stringByAppendingPathComponent:@"Caches"];
    struct stat cachesSt;
    BOOL exists = lstat(caches.fileSystemRepresentation, &cachesSt) == 0;
    if (exists && S_ISDIR(cachesSt.st_mode)) return;
    NSError *listError = nil;
    NSArray<NSString *> *entries = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:library error:&listError];
    if (!entries) return;
    NSMutableArray<NSString *> *backups = [NSMutableArray array];
    for (NSString *name in entries) {
        if ([name hasPrefix:@".GestaltEdit-Caches-"] && [name hasSuffix:@".backup"]) {
            [backups addObject:[library stringByAppendingPathComponent:name]];
        }
    }
    if (!backups.count) return;
    [backups sortUsingComparator:^NSComparisonResult(NSString *a, NSString *b) {
        NSDate *da = [[NSFileManager defaultManager] attributesOfItemAtPath:a error:nil][NSFileModificationDate];
        NSDate *db = [[NSFileManager defaultManager] attributesOfItemAtPath:b error:nil][NSFileModificationDate];
        return [da compare:db ?: NSDate.distantPast];
    }];
    NSString *chosen = backups.lastObject;
    if (exists && S_ISLNK(cachesSt.st_mode)) {
        unlink(caches.fileSystemRepresentation);
    } else if (exists && S_ISDIR(cachesSt.st_mode)) {
        NSArray *inside = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:caches error:nil];
        if (inside.count) return;
        rmdir(caches.fileSystemRepresentation);
    }
    if (rename(chosen.fileSystemRepresentation, caches.fileSystemRepresentation) == 0) {
        GXMLog(@"recovered stale Caches backup for %@", containerPath);
    }
}

static void GXMGEnsureRealCaches(NSString *containerPath) {
    if (!containerPath.length) return;
    NSString *library = [containerPath stringByAppendingPathComponent:@"Library"];
    mkdir(library.fileSystemRepresentation, 0755);
    NSString *caches = [library stringByAppendingPathComponent:@"Caches"];
    struct stat st;
    if (lstat(caches.fileSystemRepresentation, &st) == 0 && S_ISLNK(st.st_mode)) {
        unlink(caches.fileSystemRepresentation);
    }
    if (lstat(caches.fileSystemRepresentation, &st) != 0) {
        mkdir(caches.fileSystemRepresentation, 0755);
    } else if (!S_ISDIR(st.st_mode)) {
        unlink(caches.fileSystemRepresentation);
        mkdir(caches.fileSystemRepresentation, 0755);
    }
}

static int64_t GXMGGrantAppGroupParent(NSMutableDictionary<NSString *, id> *diagnostics) {
    if (![GXHotd0gAccess supported]) {
        GXMLog(@"parent grant unsupported on this OS");
        return GXMGTokenErrorParentGrant;
    }
    NSString *route = nil;
    NSDictionary<NSString *, id> *detail = nil;
    int64_t handle = [GXHotd0gAccess acquireDirectBookmarkPath:GXMGAppGroupParent];
    if (handle >= 0) {
        route = @"bookmark";
        diagnostics[@"parentHandle"] = @(handle);
        diagnostics[@"parentRoute"] = route;
        diagnostics[@"parentTokenClass"] = @"direct";
        GXMLog(@"parent grant handle=%lld route=bookmark tokenClass=direct",
               (long long)handle);
        return handle;
    }
    handle = [GXHotd0gAccess acquirePath:GXMGAppGroupParent route:&route detail:&detail];
    diagnostics[@"parentHandle"] = @(handle);
    diagnostics[@"parentRoute"] = route ?: @"";
    diagnostics[@"parentTokenClass"] = detail[@"tokenClass"] ?: @"";
    GXMLog(@"parent grant handle=%lld route=%@ tokenClass=%@ failure=%@",
           (long long)handle, route ?: @"-", detail[@"tokenClass"] ?: @"-", detail[@"failure"] ?: @"-");
    if (handle >= 0) return handle;
    return GXMGTokenErrorParentGrant;
}

static BOOL GXMGTestParentWrite(NSMutableDictionary<NSString *, id> *diagnostics) {
    NSString *test = [GXMGAppGroupParent stringByAppendingPathComponent:
                      [NSString stringWithFormat:@".gx_race_perm_%d", getpid()]];
    unlink(test.fileSystemRepresentation);
    errno = 0;
    int result = symlink("/private/tmp", test.fileSystemRepresentation);
    int code = errno;
    unlink(test.fileSystemRepresentation);
    diagnostics[@"parentWrite"] = @(result == 0 ? 0 : code);
    GXMLog(@"parent write symlink=%d errno=%d", result == 0 ? 0 : code, code);
    return result == 0;
}

#pragma mark - race query thread

static NSString *gMGRaceGroup;
static uint64_t gMGRaceFlags;
static volatile int gMGRaceGo;
static volatile double gMGRaceStart;
static volatile double gMGRaceEnd;
static NSArray<NSString *> *gMGRacePaths;
static NSArray<NSString *> *gMGRaceTokens;
static int gMGRaceCount;

static void *GXMGQueryThread(void *argument) {
    (void)argument;
    @autoreleasepool {
        NSMutableArray<NSString *> *paths = [NSMutableArray array];
        NSMutableArray<NSString *> *tokens = [NSMutableArray array];
        void *query = gMGAPI.q_create();
        if (!query) {
            gMGRacePaths = @[];
            gMGRaceTokens = @[];
            gMGRaceCount = 0;
            gMGRaceStart = GXMGNowUs();
            gMGRaceEnd = gMGRaceStart;
            gMGRaceGo = 1;
            return NULL;
        }
        gMGAPI.set_class(query, 7);
        gMGAPI.set_groups(query, GXMGXPCArray(@[gMGRaceGroup]));
        gMGAPI.set_part(query, 3);
        gMGAPI.set_flags(query, gMGRaceFlags);
        gMGRaceStart = GXMGNowUs();
        gMGRaceGo = 1;
        gMGAPI.q_iter(query, ^int(void *object) {
            const char *path = gMGAPI.o_path ? gMGAPI.o_path(object) : NULL;
            [paths addObject:path ? [NSString stringWithUTF8String:path] : @""];
            char *token = gMGAPI.c_tok ? gMGAPI.c_tok(object) : NULL;
            if (token) {
                [tokens addObject:[NSString stringWithUTF8String:token]];
                free(token);
            } else {
                [tokens addObject:@""];
            }
            return 1;
        });
        gMGRaceEnd = GXMGNowUs();
        gMGRacePaths = [paths copy];
        gMGRaceTokens = [tokens copy];
        gMGRaceCount = (int)paths.count;
        gMGAPI.q_free(query);
    }
    return NULL;
}

static int64_t GXMGRaceTokenForGroup(NSString *group, NSMutableDictionary<NSString *, id> *diagnostics) {
    if ([GXMGTokenAccess isProtectedAppGroup:group containerPath:nil]) {
        GXMLog(@"race refused protected group=%@", group);
        return GXMGTokenErrorProtectedGroup;
    }
    NSString *containerPath = GXMGContainerPathForGroup(group);
    if (!containerPath.length) return GXMGTokenErrorRaceFailed;
    if ([GXMGTokenAccess isProtectedAppGroup:group containerPath:containerPath]) {
        GXMLog(@"race refused protected container=%@ group=%@", containerPath, group);
        return GXMGTokenErrorProtectedGroup;
    }
    if (!GXMGRestoreSwapBackup(containerPath)) {
        GXMLog(@"race aborted: pending swap backup recovery failed for %@", containerPath);
        return GXMGTokenErrorRaceFailed;
    }
    GXMGRecoverStaleCachesBackup(containerPath);
    GXMLog(@"race group=%@ P=%@", group, containerPath);
    const uint64_t flags = 0xA300000000ULL; // includePath|includeInfo|includeCreator|type3
    NSString *backup = GXMGSwapBackupPath(containerPath);
    // 1.2.0-style race: sweep 0..240 us in 2 us steps with jitter.
    for (int attempt = 0; attempt < 120; attempt++) {
        struct stat current;
        if (lstat(containerPath.fileSystemRepresentation, &current) != 0 || !S_ISDIR(current.st_mode)) {
            GXMLog(@"race attempt%d aborted: container is not a real directory: %@", attempt, containerPath);
            return GXMGTokenErrorRaceFailed;
        }
        if (lstat(backup.fileSystemRepresentation, &current) == 0 && !GXMGRestoreSwapBackup(containerPath)) {
            GXMLog(@"race attempt%d aborted: stale backup recovery failed", attempt);
            return GXMGTokenErrorRaceFailed;
        }
        GXMGEnsureRealCaches(containerPath);
        int delay = attempt * 2 + (int)arc4random_uniform(2);
        NSString *symbolic = [GXMGAppGroupParent stringByAppendingPathComponent:
                              [NSString stringWithFormat:@".gx_sw_%d_%d", getpid(), attempt]];
        struct stat linkTmp;
        if (lstat(symbolic.fileSystemRepresentation, &linkTmp) == 0 && S_ISLNK(linkTmp.st_mode)) {
            unlink(symbolic.fileSystemRepresentation);
        }
        if (symlink(GXMGSystemGroupContainer.fileSystemRepresentation, symbolic.fileSystemRepresentation) != 0) {
            GXMLog(@"race attempt%d symlink setup failed errno=%d", attempt, errno);
            break;
        }
        gMGRaceGroup = group;
        gMGRaceFlags = flags;
        gMGRaceGo = 0;
        gMGRaceStart = 0;
        gMGRaceEnd = 0;
        gMGRacePaths = nil;
        gMGRaceTokens = nil;
        gMGRaceCount = -1;
        pthread_t thread;
        if (pthread_create(&thread, NULL, GXMGQueryThread, NULL) != 0) {
            GXMLog(@"race attempt%d pthread_create failed", attempt);
            unlink(symbolic.fileSystemRepresentation);
            break;
        }
        while (!gMGRaceGo) usleep(50);
        double deadline = gMGRaceStart + delay;
        while (GXMGNowUs() < deadline) {}
        errno = 0;
        int movedContainer = rename(containerPath.fileSystemRepresentation, backup.fileSystemRepresentation);
        int containerError = errno;
        int installedLink = -1;
        int linkError = 0;
        if (movedContainer == 0) {
            errno = 0;
            installedLink = rename(symbolic.fileSystemRepresentation, containerPath.fileSystemRepresentation);
            linkError = errno;
        }
        pthread_join(thread, NULL);

        // Always restore the App Group container before doing anything else.
        BOOL cleanupOK = YES;
        if (movedContainer == 0) {
            if (installedLink == 0) {
                struct stat installedSt;
                if (lstat(containerPath.fileSystemRepresentation, &installedSt) == 0) {
                    if (S_ISLNK(installedSt.st_mode)) {
                        if (unlink(containerPath.fileSystemRepresentation) != 0) cleanupOK = NO;
                    } else {
                        GXMLog(@"race attempt%d container was replaced by another object; refusing to delete", attempt);
                        cleanupOK = NO;
                    }
                } else if (errno != ENOENT) {
                    cleanupOK = NO;
                }
            }
            struct stat symbolSt;
            if (lstat(symbolic.fileSystemRepresentation, &symbolSt) == 0 && S_ISLNK(symbolSt.st_mode)) {
                unlink(symbolic.fileSystemRepresentation);
            }
            if (!GXMGRestoreSwapBackupQuiet(containerPath)) cleanupOK = NO;
        } else {
            struct stat symbolSt;
            if (lstat(symbolic.fileSystemRepresentation, &symbolSt) == 0 && S_ISLNK(symbolSt.st_mode)) {
                unlink(symbolic.fileSystemRepresentation);
            }
        }
        if (!cleanupOK) {
            GXMLog(@"race attempt%d cleanup failed; backup kept at %@", attempt, backup);
            return GXMGTokenErrorRaceFailed;
        }
        struct stat restoredSt;
        if (lstat(containerPath.fileSystemRepresentation, &restoredSt) != 0 || !S_ISDIR(restoredSt.st_mode)) {
            GXMLog(@"race attempt%d container was not restored; stopping", attempt);
            return GXMGTokenErrorRaceFailed;
        }

        NSArray<NSString *> *paths = gMGRacePaths ?: @[];
        NSArray<NSString *> *tokens = gMGRaceTokens ?: @[];
        int count = gMGRaceCount;
        double duration = gMGRaceEnd - gMGRaceStart;
        int found = 0;
        NSString *mgToken = nil;
        for (NSUInteger index = 0; index < paths.count; index++) {
            NSString *path = paths[index];
            NSString *token = index < tokens.count ? tokens[index] : @"";
            if ([path isEqualToString:containerPath] || [path hasPrefix:[containerPath stringByAppendingString:@"/"]]) found = 1;
            if ([token rangeOfString:@"systemgroup.com.apple.mobilegestaltcache"].location != NSNotFound) {
                mgToken = token;
            }
        }
        GXMLog(@"race attempt%d D=%d dur=%.0fus cnt=%d found=%d r1=%d(e%d) r2=%d(e%d)",
               attempt, delay, duration, count, found,
               movedContainer, containerError, installedLink, linkError);
        if (mgToken.length) {
            NSString *tokenPath = GXMGTokenPath(mgToken);
            GXMLog(@"race WIN parent token path=%@ tail=%@", tokenPath,
                   mgToken.length > 180 ? [mgToken substringFromIndex:mgToken.length - 180] : mgToken);
            if (![tokenPath hasPrefix:GXMGSystemGroupCaches]) {
                GXMLog(@"race token path mismatch; ignoring");
                continue;
            }
            int64_t handle = gMGAPI.consume(mgToken.UTF8String);
            if (handle >= 0) {
                diagnostics[@"raceAttempts"] = @(attempt + 1);
                diagnostics[@"raceDelay"] = @(delay);
                diagnostics[@"tokenTail"] = mgToken.length > 200 ? [mgToken substringFromIndex:mgToken.length - 200] : mgToken;
                return handle;
            }
            GXMLog(@"race consume failed handle=%lld errno=%d", (long long)handle, errno);
            return GXMGTokenErrorConsume;
        }
        if (!found || count < 1) {
            GXMLog(@"race attempt%d verify miss; retrying without moving container away", attempt);
            NSString *refreshed = GXMGContainerPathForGroup(group);
            if (!refreshed.length) {
                GXMLog(@"race attempt%d verify miss; could not resolve current container", attempt);
                return GXMGTokenErrorRaceFailed;
            }
            if (![refreshed isEqualToString:containerPath]) {
                if ([GXMGTokenAccess isProtectedAppGroup:group containerPath:refreshed]) {
                    GXMLog(@"race attempt%d container drifted to protected path %@; stopping", attempt, refreshed);
                    return GXMGTokenErrorProtectedGroup;
                }
                GXMLog(@"race attempt%d containerPath switched %@ -> %@", attempt, containerPath, refreshed);
                containerPath = refreshed;
                backup = GXMGSwapBackupPath(containerPath);
                if (!GXMGRestoreSwapBackup(containerPath)) {
                    GXMLog(@"race attempt%d new container pending backup recovery failed", attempt);
                    return GXMGTokenErrorRaceFailed;
                }
                GXMGRecoverStaleCachesBackup(containerPath);
            }
        }
    }
    return GXMGTokenErrorRaceFailed;
}

static BOOL GXMGLegacyNeedsRace(void) {
    NSOperatingSystemVersion os = NSProcessInfo.processInfo.operatingSystemVersion;
    return (os.majorVersion > 27) || (os.majorVersion == 27 && os.minorVersion >= 3);
}

/// On iOS < 27.3 the legacy path only swaps `<AppGroup>/Library/Caches` for a
/// symlink to the MG Caches directory; it never touches the container root,
/// Preferences plist or LiveContainer data. Allow that narrow path to use
/// LiveContainer's active App Group while keeping 27.3+ root races protected.
static BOOL GXMGLegacyProtectedGroupAllowed(NSString *group, NSString * _Nullable containerPath) {
    if (![GXMGTokenAccess isProtectedAppGroup:group containerPath:containerPath]) return YES;
    if (GXMGLegacyNeedsRace()) return NO;
    if (![GXEntitlementsReader isRunningInLiveContainer]) return NO;
    NSString *lcGroup = [GXEntitlementsReader liveContainerActiveAppGroup];
    if (!lcGroup.length || ![group isEqualToString:lcGroup]) return NO;
    if (containerPath.length) {
        NSString *lcPath = GXMGCanonicalPath([GXEntitlementsReader liveContainerAppGroupPath]);
        NSString *canonical = GXMGCanonicalPath(containerPath);
        if (!lcPath.length || !canonical.length || ![canonical isEqualToString:lcPath]) return NO;
    }
    return YES;
}

static int64_t GXMGLegacyTokenForGroup(NSString *group, NSMutableDictionary<NSString *, id> *diagnostics) {
    if ([GXMGTokenAccess isProtectedAppGroup:group containerPath:nil] &&
        !GXMGLegacyProtectedGroupAllowed(group, nil)) {
        GXMLog(@"legacy refused protected group=%@", group);
        return GXMGTokenErrorProtectedGroup;
    }
    NSString *containerPath = GXMGContainerPathForGroup(group);
    if (!containerPath.length) return GXMGTokenErrorLegacyFailed;
    if ([GXMGTokenAccess isProtectedAppGroup:group containerPath:containerPath] &&
        !GXMGLegacyProtectedGroupAllowed(group, containerPath)) {
        GXMLog(@"legacy refused protected container=%@ group=%@", containerPath, group);
        return GXMGTokenErrorProtectedGroup;
    }
    if ([GXMGTokenAccess isProtectedAppGroup:group containerPath:containerPath]) {
        GXMLog(@"legacy allowed LiveContainer Caches-only route group=%@ container=%@", group, containerPath);
    }
    if (!GXMGRestoreSwapBackup(containerPath)) {
        GXMLog(@"legacy aborted: pending swap backup recovery failed for %@", containerPath);
        return GXMGTokenErrorLegacyFailed;
    }
    GXMGRecoverStaleCachesBackup(containerPath);
    GXMGEnsureRealCaches(containerPath);
    NSString *caches = [containerPath stringByAppendingPathComponent:@"Library/Caches"];
    __block int64_t acquired = GXMGTokenErrorLegacyFailed;
    __block NSString *tokenTail = @"";
    NSError *restoreError = nil;
    BOOL restored = GXWithTemporaryCacheLink([NSURL fileURLWithPath:caches], GXMGSystemGroupCaches, ^int64_t {
        // iOS 26 uses a different value for the high query flag bits
        // (0x0800000000 instead of 0x8000000000; see upstream worse_query
        // alt_flags). Try the 27.x flag first, then the iOS 26 variants.
        const uint64_t flagCandidates[] = {0x8100000000ULL, 0x0900000000ULL, 0x0800000000ULL};
        uint64_t usedFlags = flagCandidates[0];
        NSArray<NSString *> *lastPaths = @[];
        for (size_t flagIndex = 0; flagIndex < sizeof(flagCandidates) / sizeof(flagCandidates[0]); flagIndex++) {
            uint64_t flags = flagCandidates[flagIndex];
            usedFlags = flags;
            NSArray<NSString *> *tokens = nil;
            lastPaths = GXMGQuery(group, 3, flags, &tokens);
            NSString *token = (tokens.count && tokens.firstObject.length) ? tokens.firstObject : nil;
            tokenTail = token.length > 180 ? [token substringFromIndex:token.length - 180] : (token ?: @"");
            GXMLog(@"legacy query flags=0x%llx group=%@ count=%lu tok=%d tail=%@",
                   (unsigned long long)flags, group, (unsigned long)lastPaths.count,
                   token ? 1 : 0, tokenTail.length ? tokenTail : @"-");
            if (!token.length) continue;
            NSString *tokenPath = GXMGTokenPath(token);
            if (![tokenPath hasPrefix:GXMGSystemGroupCaches]) {
                GXMLog(@"legacy token path mismatch (flags=0x%llx): %@",
                       (unsigned long long)flags, tokenPath);
                continue;
            }
            int64_t handle = gMGAPI.consume(token.UTF8String);
            if (handle < 0) {
                GXMLog(@"legacy consume failed handle=%lld errno=%d", (long long)handle, errno);
                return GXMGTokenErrorConsume;
            }
            diagnostics[@"legacyFlags"] = @(flags);
            return handle;
        }
        return GXMGTokenErrorLegacyFailed;
    }, &acquired, &restoreError);
    if (!restored) {
        if (acquired >= 0) {
            if (gMGAPI.release) gMGAPI.release(acquired);
            acquired = GXMGTokenErrorConsume;
        }
        GXMLog(@"legacy Caches restore failed: %@", restoreError.localizedDescription ?: @"unknown");
    }
    if (acquired >= 0) {
        diagnostics[@"legacyTokenTail"] = tokenTail;
        diagnostics[@"legacyGroup"] = group;
    }
    return acquired;
}

@implementation GXMGTokenAccess

+ (BOOL)handlesPath:(NSString *)path {
    if (![path isKindOfClass:NSString.class] || !path.length) return NO;
    NSString *canonical = [path hasPrefix:@"/var/"] ? [@"/private" stringByAppendingString:path] : path;
    return [canonical isEqualToString:GXMGSystemGroupContainer] ||
           [canonical hasPrefix:[GXMGSystemGroupContainer stringByAppendingString:@"/"]];
}

+ (BOOL)isProtectedAppGroup:(NSString *)group containerPath:(nullable NSString *)containerPath {
    NSString *lowerGroup = group.lowercaseString ?: @"";
    // LiveContainer's own App Group names are always sensitive. SideStore /
    // AltStore groups are also protected standalone, but LiveContainer ships
    // both groups by default and only one is active; inside LiveContainer a
    // non-active store group may be empty and safe after the content checks below.
    if ([lowerGroup containsString:@"livecontainer"]) return YES;
    BOOL inLC = [GXEntitlementsReader isRunningInLiveContainer];
    if (!inLC && ([lowerGroup containsString:@"sidestore"] || [lowerGroup containsString:@"altstore"])) return YES;
    NSString *lcGroup = [GXEntitlementsReader liveContainerActiveAppGroup];
    if (lcGroup.length && [group isEqualToString:lcGroup]) return YES;

    NSString *canonical = GXMGCanonicalPath(containerPath);
    NSString *lcPath = GXMGCanonicalPath([GXEntitlementsReader liveContainerAppGroupPath]);
    if (lcPath.length && canonical.length &&
        ([canonical isEqualToString:lcPath] ||
         [canonical hasPrefix:[lcPath stringByAppendingString:@"/"]])) {
        return YES;
    }
    if (!canonical.length) return NO;

    NSString *home = GXMGCanonicalPath(NSHomeDirectory());
    NSString *bundle = GXMGCanonicalPath(NSBundle.mainBundle.bundlePath);
    NSString *prefix = [canonical stringByAppendingString:@"/"];
    if ((home.length && ([home isEqualToString:canonical] || [home hasPrefix:prefix])) ||
        (bundle.length && ([bundle isEqualToString:canonical] || [bundle hasPrefix:prefix]))) {
        return YES;
    }

    NSFileManager *fm = NSFileManager.defaultManager;
    for (NSString *marker in @[@"LiveContainer", @"Apps", @"Database"]) {
        if ([fm fileExistsAtPath:[canonical stringByAppendingPathComponent:marker]]) return YES;
    }

    NSString *prefsDir = [canonical stringByAppendingPathComponent:@"Library/Preferences"];
    NSString *groupPlist = [prefsDir stringByAppendingPathComponent:[group stringByAppendingString:@".plist"]];
    if (GXMGPlistContainsHostCertKeys(groupPlist)) return YES;

    NSArray<NSString *> *prefFiles = [fm contentsOfDirectoryAtPath:prefsDir error:nil];
    for (NSString *name in prefFiles) {
        if (![name hasSuffix:@".plist"]) continue;
        if (GXMGPlistContainsHostCertKeys([prefsDir stringByAppendingPathComponent:name])) return YES;
        if (inLC) return YES;
    }

    // Inside LiveContainer, only a container with no user data is safe to use.
    // Container manager / LiveContainer may create empty skeleton directories
    // (Library/Preferences, Documents, tmp, etc.), which are harmless; any real
    // file, non-empty directory, plist, or Caches/GestaltEdit content is allowed
    // only in the known cache/GestaltEdit locations.
    if (inLC) {
        NSArray<NSString *> *rootEntries = [fm contentsOfDirectoryAtPath:canonical error:nil];
        for (NSString *name in rootEntries) {
            if ([name isEqualToString:@".com.apple.mobile_container_manager.metadata.plist"]) continue;
            if ([name isEqualToString:@"GestaltEdit"]) continue;
            NSString *item = [canonical stringByAppendingPathComponent:name];
            BOOL isDir = NO;
            if (![fm fileExistsAtPath:item isDirectory:&isDir]) continue;
            if ([name isEqualToString:@"Library"]) {
                NSArray<NSString *> *libraryEntries = [fm contentsOfDirectoryAtPath:item error:nil];
                for (NSString *libName in libraryEntries) {
                    if ([libName isEqualToString:@"Caches"]) continue;
                    NSString *libItem = [item stringByAppendingPathComponent:libName];
                    if ([libName isEqualToString:@"Preferences"]) {
                        NSArray<NSString *> *prefs = [fm contentsOfDirectoryAtPath:libItem error:nil];
                        if (prefs.count == 0) continue;
                        return YES;
                    }
                    BOOL libIsDir = NO;
                    if ([fm fileExistsAtPath:libItem isDirectory:&libIsDir] && libIsDir) {
                        NSArray<NSString *> *sub = [fm contentsOfDirectoryAtPath:libItem error:nil];
                        if (sub.count == 0) continue;
                    }
                    return YES;
                }
                continue;
            }
            if (isDir) {
                NSArray<NSString *> *contents = [fm contentsOfDirectoryAtPath:item error:nil];
                if (contents.count == 0) continue;
            }
            return YES;
        }
    }
    return NO;
}

+ (BOOL)restoreContainerContentsFromDirectory:(NSString *)sourceDir toDirectory:(NSString *)destDir {
    if (!sourceDir.length || !destDir.length) return NO;
    if ([GXMGCanonicalPath(sourceDir) isEqualToString:GXMGCanonicalPath(destDir)]) return YES;
    BOOL restored = GXMGMergeDirectoryContents(sourceDir, destDir);
    if (restored) {
        [NSFileManager.defaultManager removeItemAtPath:sourceDir error:nil];
    }
    return restored;
}

+ (int64_t)acquireForPath:(NSString *)path {
    return [self acquireForPath:path route:GXAccessRouteSelected()];
}

+ (int64_t)acquireForPath:(NSString *)path route:(GXAccessRoute)selectedRoute {
    if (![self handlesPath:path]) return GXMGTokenErrorUnsupported;
    NSLock *lock = GXMLock();
    [lock lock];
    @try {
        NSMutableDictionary<NSString *, id> *diagnostics = [NSMutableDictionary dictionary];
        diagnostics[@"path"] = path;
        diagnostics[@"route"] = GXAccessRouteName(selectedRoute);
        gMGLastDiagnostics = diagnostics;
        if (!GXMGLoadAPI()) {
            gMGLogTag = @"access";
            GXMLog(@"container-manager symbols unavailable");
            return GXMGTokenErrorLibrary;
        }
        NSArray<NSString *> *groups = [GXEntitlementsReader usableAppGroups];
        diagnostics[@"groups"] = groups;
        NSMutableArray<NSString *> *safeGroups = [NSMutableArray array];
        NSMutableArray<NSString *> *protectedGroups = [NSMutableArray array];
        for (NSString *group in groups) {
            NSString *containerPath = GXMGExistingContainerPathForGroup(group) ?: @"";
            if ([self isProtectedAppGroup:group containerPath:containerPath]) {
                [protectedGroups addObject:group];
                GXMLog(@"refusing protected App Group %@ (%@) to protect LiveContainer/app data", group, containerPath.length ? containerPath : @"-");
            } else {
                [safeGroups addObject:group];
            }
        }
        if (protectedGroups.count) diagnostics[@"protectedGroups"] = protectedGroups;
        if (safeGroups.count) diagnostics[@"safeGroups"] = safeGroups;
        NSOperatingSystemVersion os = NSProcessInfo.processInfo.operatingSystemVersion;
        BOOL needRace = (os.majorVersion > 27) || (os.majorVersion == 27 && os.minorVersion >= 3);
        NSString *osText = [NSString stringWithFormat:@"%ld.%ld.%ld", (long)os.majorVersion, (long)os.minorVersion, (long)os.patchVersion];
        diagnostics[@"os"] = osText;
        NSMutableArray<NSString *> *legacyGroups = [safeGroups mutableCopy];
        if (!needRace && [GXEntitlementsReader isRunningInLiveContainer]) {
            NSString *lcGroup = [GXEntitlementsReader liveContainerActiveAppGroup];
            NSString *lcPath = GXMGCanonicalPath([GXEntitlementsReader liveContainerAppGroupPath]);
            NSString *actualPath = lcGroup.length ? GXMGCanonicalPath(GXMGExistingContainerPathForGroup(lcGroup)) : @"";
            if (lcGroup.length && ![legacyGroups containsObject:lcGroup] &&
                lcPath.length && actualPath.length && [actualPath isEqualToString:lcPath]) {
                [legacyGroups addObject:lcGroup];
                GXMLog(@"legacy route: allowing LiveContainer active App Group %@ for Caches-only swap on iOS < 27.3", lcGroup);
            } else if (lcGroup.length) {
                GXMLog(@"legacy route: LiveContainer active App Group unavailable (path=%@ expected=%@)", actualPath.length ? actualPath : @"-", lcPath.length ? lcPath : @"-");
            }
        }
        if (legacyGroups.count) diagnostics[@"legacyGroups"] = legacyGroups;
        if (!legacyGroups.count) {
            gMGLogTag = selectedRoute == GXAccessRouteWorseQuery ? @"worse_query" :
                        (selectedRoute == GXAccessRouteHotd0g ? @"splork" : @"access");
            if (protectedGroups.count || [GXEntitlementsReader isRunningInLiveContainer]) {
                GXMLog(@"acquire path=%@ os=%@ route=%@: blocked on iOS 27.3+ to protect LiveContainer certificate/App Group data (groups=%@ protected=%@)",
                       path, osText, GXAccessRouteName(selectedRoute),
                       groups.count ? [groups componentsJoinedByString:@","] : @"-",
                       protectedGroups.count ? [protectedGroups componentsJoinedByString:@","] : @"-");
                return GXMGTokenErrorProtectedGroup;
            }
            GXMLog(@"acquire path=%@ os=%@ route=%@: no usable signed App Group", path, osText, GXAccessRouteName(selectedRoute));
            return GXMGTokenErrorNoGroup;
        }

        // Manual hotd0g on pre-27.3: hotd0g parent grant (Photos route) plus the
        // legacy App Group container query that produces the MG scope on this OS.
        if (selectedRoute == GXAccessRouteHotd0g && !needRace) {
            gMGLogTag = @"splork";
            diagnostics[@"mode"] = @"splork+legacy";
            GXMLog(@"acquire path=%@ os=%@ route=splork (parent grant + legacy App Group query) groups=%@",
                   path, osText, [legacyGroups componentsJoinedByString:@","] ?: @"-");
            int64_t parentHandle = GXMGGrantAppGroupParent(diagnostics);
            if (parentHandle >= 0) GXMGRecoverPendingSwapBackups();
            BOOL parentWritable = GXMGTestParentWrite(diagnostics);
            diagnostics[@"canRace"] = @(parentWritable);
            if (parentHandle < 0 || !parentWritable) {
                GXMLog(@"splork parent grant did not open the App Group parent; trying legacy App Group query");
            }
            gMGLogTag = @"mgcache";
            GXMLog(@"legacy App Group query (selected route=splork)");
            int64_t handle = GXMGTokenErrorLegacyFailed;
            for (NSString *group in legacyGroups) {
                handle = GXMGLegacyTokenForGroup(group, diagnostics);
                if (handle >= 0) break;
            }
            if (parentHandle >= 0) {
                if (gMGAPI.release) gMGAPI.release(parentHandle);
                parentHandle = -1;
            }
            if (handle < 0 && handle != GXMGTokenErrorProtectedGroup) handle = GXMGTokenErrorLegacyFailed;
            diagnostics[@"handle"] = @(handle);
            if (handle >= 0) {
                BOOL writable = access(GXMGSystemGroupCaches.fileSystemRepresentation, W_OK) == 0;
                diagnostics[@"cachesWritable"] = @(writable);
                GXMLog(@"granted handle=%lld cachesWritable=%d", (long long)handle, writable);
                return handle;
            }
            gMGLogTag = @"splork";
            GXMLog(@"failed: %@ (%lld)", [self descriptionForError:handle], (long long)handle);
            return handle;
        }

        // Worse_query route (manual), or Auto on iOS < 27.3.
        if (selectedRoute == GXAccessRouteWorseQuery || !needRace) {
            gMGLogTag = @"worse_query";
            diagnostics[@"mode"] = @"legacy";
            GXMLog(@"acquire path=%@ os=%@ selected=%@ method=worse_query mode=legacy groups=%@",
                   path, osText, GXAccessRouteName(selectedRoute), [legacyGroups componentsJoinedByString:@","] ?: @"-");
            int64_t handle = GXMGTokenErrorLegacyFailed;
            for (NSString *group in legacyGroups) {
                handle = GXMGLegacyTokenForGroup(group, diagnostics);
                if (handle >= 0) break;
            }
            if (handle < 0 && handle != GXMGTokenErrorProtectedGroup) handle = GXMGTokenErrorLegacyFailed;
            diagnostics[@"handle"] = @(handle);
            if (handle >= 0) {
                BOOL writable = access(GXMGSystemGroupCaches.fileSystemRepresentation, W_OK) == 0;
                diagnostics[@"cachesWritable"] = @(writable);
                GXMLog(@"granted handle=%lld cachesWritable=%d", (long long)handle, writable);
                return handle;
            }
            GXMLog(@"failed: %@ (%lld)", [self descriptionForError:handle], (long long)handle);
            return handle;
        }

        // iOS 27.3+: hotd0g parent grant + single-group race.
        gMGLogTag = @"splork";
        diagnostics[@"mode"] = @"race";
        GXMLog(@"acquire path=%@ os=%@ selected=%@ mode=race groups=%@",
               path, osText, GXAccessRouteName(selectedRoute), [safeGroups componentsJoinedByString:@","] ?: @"-");
        int64_t parentHandle = GXMGGrantAppGroupParent(diagnostics);
        if (parentHandle >= 0) GXMGRecoverPendingSwapBackups();
        BOOL canRace = GXMGTestParentWrite(diagnostics);
        diagnostics[@"canRace"] = @(canRace);
        if (!canRace) {
            GXMLog(@"race unavailable: no write access to App Group parent (grant=%lld)", (long long)parentHandle);
        }
        int64_t handle = GXMGTokenErrorRaceFailed;
        if (canRace) {
            gMGLogTag = @"mgcache";
            for (NSString *group in safeGroups) {
                handle = GXMGRaceTokenForGroup(group, diagnostics);
                if (handle >= 0) break;
            }
        }
        if (parentHandle >= 0) {
            if (gMGAPI.release) gMGAPI.release(parentHandle);
            parentHandle = -1;
        }
        if (handle >= 0) {
            diagnostics[@"handle"] = @(handle);
            BOOL writable = access(GXMGSystemGroupCaches.fileSystemRepresentation, W_OK) == 0;
            diagnostics[@"cachesWritable"] = @(writable);
            GXMLog(@"granted handle=%lld cachesWritable=%d", (long long)handle, writable);
            return handle;
        }
        if (selectedRoute == GXAccessRouteAuto) {
            // Legacy Caches-only symlinks do not work on iOS 27.3+; do not
            // touch the App Group Library after a failed race.
            if (handle != GXMGTokenErrorProtectedGroup) handle = GXMGTokenErrorRaceFailed;
        }
        diagnostics[@"handle"] = @(handle);
        gMGLogTag = selectedRoute == GXAccessRouteHotd0g ? @"splork" : @"access";
        GXMLog(@"failed: %@ (%lld)", [self descriptionForError:handle], (long long)handle);
        return handle;
    } @finally {
        [lock unlock];
    }
}

+ (NSDictionary<NSString *, id> *)diagnostics {
    return gMGLastDiagnostics ? [gMGLastDiagnostics copy] : @{};
}

+ (NSString *)descriptionForError:(int64_t)code {
    switch (code) {
        case GXMGTokenErrorUnsupported: return @"not a MobileGestalt cache path";
        case GXMGTokenErrorNoGroup: return @"no usable signed App Group";
        case GXMGTokenErrorLibrary: return @"container manager symbols unavailable";
        case GXMGTokenErrorParentGrant: return @"splork could not grant the App Group parent";
        case GXMGTokenErrorRaceFailed: return @"27.3 race did not obtain the MobileGestalt token";
        case GXMGTokenErrorLegacyFailed: return @"legacy symlink query returned no token";
        case GXMGTokenErrorConsume: return @"the MobileGestalt scope token was rejected";
        case GXMGTokenErrorProtectedGroup: return @"blocked on iOS 27.3+ to protect LiveContainer's certificate and App Group data";
        default: return @"unknown MobileGestalt token failure";
    }
}

@end
