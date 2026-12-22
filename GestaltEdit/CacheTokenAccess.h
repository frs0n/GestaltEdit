// SPDX-License-Identifier: GPL-3.0-only
//
//  CacheTokenAccess.h
//  Splork
//
//  Unified MobileGestalt cache access built on top of the upstream hotd0g PoC.
//  Works with a single ordinary App Group:
//
//  iOS <= 27.2: symlink the App Group's Library/Caches to the MobileGestalt Caches
//               directory, then issue class 7 / part 3 with type3 flags
//               (0x8100000000) and consume the returned scope.
//
//  iOS 27.3+:  hotd0g PhotosFileProvider grants write access to
//               /private/var/mobile/Containers/Shared/AppGroup. During a single
//               class 7 / part 3 query (0xA300000000), swap the App Group
//               container root to a symlink pointing at the MobileGestalt container after
//               verify and before token encoding. The resulting type3 token
//               covers the MobileGestalt Caches directory. The parent grant also
//               requires Siri or a VoiceShortcuts mach-lookup entitlement.
//
//  Both paths produce the same handle: com.apple.app-sandbox.read-write over
//  .../systemgroup.com.apple.mobilegestaltcache/Library/Caches.

#ifndef CacheTokenAccess_h
#define CacheTokenAccess_h

#import <Foundation/Foundation.h>

int64_t splork_acquire(NSString **message);
void splork_release(int64_t handle);

#endif /* CacheTokenAccess_h */
