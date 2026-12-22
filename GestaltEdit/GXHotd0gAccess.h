// SPDX-License-Identifier: GPL-3.0-only
//
//  GXHotd0gAccess.h
//
//  hotd0g backend. Adapted from hotd0g - a sandbox escape for iOS 15.0 to 27.3 (RC),
//  Copyright (C) 2026 Simon Münch (lostfnm), GPL-3.0.
//  https://github.com/lostfnm/hotd0g
//
//  Why this exists: worse_query is fixed from iOS 27.3 beta 2 on
//  (containermanagerd canonicalizes the container data root before building part URLs),
//  so this implementation needs a second, independent route on 27.3 and later. hotd0g reaches
//  /private/var/mobile/{Containers,Media,Library} by asking siriactionsd
//  (com.apple.siri.VoiceShortcuts.xpc) to resolve a bookmark we forged:
//
//    fp:/<blob>/<provider>/<domain>/<item>
//
//  -resolveBookmarkData:completion: has no VCAccessSpecifier check and never verifies
//  <blob>, so the FileProvider we name resolves <item> inside its own sandbox.
//  PhotosFileProvider traverses out of its tree into Containers/Media; LocalStorage
//  resolves `fid=<inode>` for anything we can name an inode for.
//
//  The consumed scope token is a plain sandbox extension handle, so callers release it
//  with sandbox_extension_release (worse_query_release) like any other lease.

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, GXHotd0gError) {
    GXHotd0gErrorUnsupported = -1,   // not a device build / OS outside 15.0 - 27.x
    GXHotd0gErrorConnect = -2,       // VoiceShortcuts XPC did not answer the control call
    GXHotd0gErrorCarrier = -3,       // no bookmark could be used as a carrier
    GXHotd0gErrorForge = -4,         // carrier bookmark rewrite failed
    GXHotd0gErrorRefused = -5,       // daemon answered without a scope token
    GXHotd0gErrorTimeout = -6,       // no reply from resolveBookmarkData:
    GXHotd0gErrorNoInode = -7,       // LocalStorage route: target inode unknown
    GXHotd0gErrorConsume = -8,       // sandbox_extension_consume rejected the token
    GXHotd0gErrorOutside = -9,       // target outside every root this route reaches
};

typedef NS_ENUM(NSInteger, GXAccessRoute) {
    GXAccessRouteAuto = 0,           // default: pick the working route automatically
    GXAccessRouteHotd0g = 1,         // force siriactionsd bookmark forge
    GXAccessRouteWorseQuery = 2,     // force App Group / Library.Caches route
};

/// NSUserDefaults key holding the selected GXAccessRoute; shared with Swift.
extern NSString *const GXAccessRouteDefaultsKey;

/// Selected route (default GXAccessRouteAuto).
GXAccessRoute GXAccessRouteSelected(void);
/// Persist a route and drop the previous hotd0g connection/cache.
void GXSetAccessRoute(GXAccessRoute route);
/// "auto" / "splork" / "worse_query".
NSString *GXAccessRouteName(GXAccessRoute route);

@interface GXHotd0gAccess : NSObject

+ (BOOL)supported;
/// Short build tag, also shown in About so a stale install is obvious.
+ (NSString *)backendTag;
/// Connected AND the harness control call replied. Cached; `reset` clears it.
+ (BOOL)available;
+ (void)reset;

/// Consume a scope for `path`. Returns a sandbox extension handle (>= 0) or GXHotd0gError.
+ (int64_t)acquirePath:(NSString *)path;
/// Resolve a plain bookmark of `path` through siriactionsd (ungated method). Used
/// when the path itself is bookmarkable by the app, e.g. the App Group parent.
+ (int64_t)acquireDirectBookmarkPath:(NSString *)path;
+ (int64_t)acquirePath:(NSString *)path
                 route:(NSString *_Nullable *_Nullable)route
                detail:(NSDictionary<NSString *, id> *_Nullable *_Nullable)detail;

/// Which sub-route a path would use: "photos", "fid" or "none".
+ (NSString *)plannedRouteForPath:(NSString *)path;

+ (NSDictionary<NSString *, id> *)diagnostics;
+ (NSString *)descriptionForError:(int64_t)code;

@end

NS_ASSUME_NONNULL_END
