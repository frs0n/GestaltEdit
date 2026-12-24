// SPDX-License-Identifier: GPL-3.0-only
#import "GXCacheDirectory.h"
#include <sys/stat.h>
#include <errno.h>

static NSError *GXCacheError(int code, NSURL *url) {
    return [NSError errorWithDomain:NSPOSIXErrorDomain code:code
                           userInfo:@{NSFilePathErrorKey: url.path}];
}

static BOOL GXWithTemporaryCacheLinkUnlocked(NSURL *caches, NSString *target,
                              int64_t (^operation)(void), int64_t *result,
                              NSError **error) {
    NSFileManager *files = NSFileManager.defaultManager;
    struct stat original;
    BOOL existed = lstat(caches.fileSystemRepresentation, &original) == 0;
    if (!existed && errno != ENOENT) {
        if (error) *error = GXCacheError(errno, caches);
        return NO;
    }
    if (!existed || S_ISLNK(original.st_mode)) {
        // Recover a Caches directory left behind by an interrupted swap instead
        // of abandoning the saved original backup.
        NSURL *parent = caches.URLByDeletingLastPathComponent;
        NSArray<NSURL *> *entries = [files contentsOfDirectoryAtURL:parent includingPropertiesForKeys:nil options:0 error:nil];
        NSMutableArray<NSURL *> *backups = [NSMutableArray array];
        for (NSURL *entry in entries) {
            NSString *name = entry.lastPathComponent;
            if ([name hasPrefix:@".GestaltEdit-Caches-"] && [name hasSuffix:@".backup"]) [backups addObject:entry];
        }
        if (backups.count) {
            [backups sortUsingComparator:^NSComparisonResult(NSURL *a, NSURL *b) {
                NSDate *da = [[NSFileManager defaultManager] attributesOfItemAtPath:a.path error:nil][NSFileModificationDate];
                NSDate *db = [[NSFileManager defaultManager] attributesOfItemAtPath:b.path error:nil][NSFileModificationDate];
                return [da compare:db ?: NSDate.distantPast];
            }];
            NSURL *chosen = backups.lastObject;
            NSFileManager *fm = NSFileManager.defaultManager;
            if (existed && S_ISLNK(original.st_mode)) unlink(caches.fileSystemRepresentation);
            if (rename(chosen.path.fileSystemRepresentation, caches.path.fileSystemRepresentation) == 0) {
                existed = lstat(caches.fileSystemRepresentation, &original) == 0;
            }
        }
    }
    NSURL *backup = [caches.URLByDeletingLastPathComponent URLByAppendingPathComponent:
                     [NSString stringWithFormat:@".GestaltEdit-Caches-%@.backup", NSUUID.UUID.UUIDString]];
    if (existed && ![files moveItemAtURL:caches toURL:backup error:error]) return NO;

    NSError *setupError = nil;
    BOOL installed = [files createSymbolicLinkAtPath:caches.path withDestinationPath:target error:&setupError];
    struct stat installedLink;
    BOOL identified = NO;
    if (installed) {
        if (lstat(caches.fileSystemRepresentation, &installedLink) != 0) {
            setupError = GXCacheError(errno, caches);
        } else if (!S_ISLNK(installedLink.st_mode)) {
            setupError = GXCacheError(EBUSY, caches);
        } else {
            identified = YES;
        }
    }
    NSError *restoreError = nil;
    @try {
        if (identified) *result = operation();
    } @finally {
        // Do not remove a replacement created by another process. If cleanup
        // cannot finish, leave the saved original in place for recovery.
        BOOL canRestore = YES;
        if (installed) {
            struct stat current;
            if (lstat(caches.fileSystemRepresentation, &current) == 0) {
                if (!identified || !S_ISLNK(current.st_mode) ||
                    current.st_dev != installedLink.st_dev || current.st_ino != installedLink.st_ino) {
                    restoreError = GXCacheError(EBUSY, backup);
                    canRestore = NO;
                } else {
                    canRestore = [files removeItemAtURL:caches error:&restoreError];
                }
            } else if (errno != ENOENT) {
                restoreError = GXCacheError(errno, caches);
                canRestore = NO;
            }
        }
        if (canRestore && existed) {
            [files moveItemAtURL:backup toURL:caches error:&restoreError];
        } else if (canRestore && installed) {
            [files createDirectoryAtURL:caches withIntermediateDirectories:NO attributes:nil error:&restoreError];
        }
    }
    if (error) *error = restoreError ?: setupError;
    return identified && restoreError == nil;
}

BOOL GXWithTemporaryCacheLink(NSURL *caches, NSString *target,
                              int64_t (^operation)(void), int64_t *result,
                              NSError **error) {
    // MobileGestalt and system preferences use different background actors but
    // share the same signed App Group. Never swap its cache link concurrently.
    static NSRecursiveLock *lock;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ lock = NSRecursiveLock.new; });
    [lock lock];
    @try { return GXWithTemporaryCacheLinkUnlocked(caches, target, operation, result, error); }
    @finally { [lock unlock]; }
}
