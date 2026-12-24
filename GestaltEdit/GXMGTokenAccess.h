// SPDX-License-Identifier: GPL-3.0-only
//
//  GXMGTokenAccess.h
//  GestaltEdit
//
//  Unified MobileGestalt cache token route (no private entitlements).
//
//  Final target is always the same type3 sandbox extension:
//      com.apple.app-sandbox.read-write
//      /private/var/containers/Shared/SystemGroup/
//          systemgroup.com.apple.mobilegestaltcache/Library/Caches
//
//  iOS 27.0.1 and older:
//      symlink the signed App Group's Library/Caches to the MG Caches directory,
//      then issue class 7 / part 3 (no partDomain) with flags 0x8100000000.
//
//  iOS 27.3 and newer (canonicalURLForPart fix):
//      single-App-Group TOCTOU race. During a class 7 / part 3 (no partDomain)
//      query, swap the App Group container root to a symlink pointing at the MG
//      container after verify, before token encoding. The token is issued for
//      the MG Caches directory. Swapping the container root needs write access
//      to /private/var/mobile/Containers/Shared/AppGroup, obtained through the
//      hotd0g PhotosFileProvider traversal.
//
//  Both paths return the same consumed handle. Callers release it with
//  worse_query_release()/sandbox_extension_release().

#import <Foundation/Foundation.h>
#import "GXHotd0gAccess.h"

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, GXMGTokenError) {
    GXMGTokenErrorUnsupported = -40,    // not a MobileGestalt cache path
    GXMGTokenErrorNoGroup = -41,        // no usable signed App Group
    GXMGTokenErrorLibrary = -42,        // container manager symbols missing
    GXMGTokenErrorParentGrant = -43,    // no hotd0g scope for the App Group parent
    GXMGTokenErrorRaceFailed = -44,     // race attempts did not produce the token
    GXMGTokenErrorLegacyFailed = -45,   // legacy symlink query produced no token
    GXMGTokenErrorConsume = -46,        // sandbox_extension_consume rejected it
    GXMGTokenErrorProtectedGroup = -47, // only active host App Group available (refused to protect cert/data)
};

@interface GXMGTokenAccess : NSObject

/// YES for any path inside systemgroup.com.apple.mobilegestaltcache.
+ (BOOL)handlesPath:(NSString *)path;

/// YES when the group/container belongs to LiveContainer or holds host/store
/// certificate or app data that must never undergo container-root renaming.
+ (BOOL)isProtectedAppGroup:(NSString *)group containerPath:(nullable NSString *)containerPath;

/// Restores non-metadata files from an archived container directory back into
/// the active container directory, merging subdirectories without clobbering
/// the new container's MobileContainerManager metadata plist.
+ (BOOL)restoreContainerContentsFromDirectory:(NSString *)sourceDir toDirectory:(NSString *)destDir;

/// Acquires and consumes a scope covering the MG Caches directory using the
/// selected access route (Auto / hotd0g / worse_query).
+ (int64_t)acquireForPath:(NSString *)path route:(GXAccessRoute)route;
/// Acquires with GXAccessRouteSelected().
+ (int64_t)acquireForPath:(NSString *)path;

/// Last acquisition attempt diagnostics (for logs / About).
+ (NSDictionary<NSString *, id> *)diagnostics;
+ (NSString *)descriptionForError:(int64_t)code;

@end

NS_ASSUME_NONNULL_END
