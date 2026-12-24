// 来源：LCSign 的 LCEntitlementsReader；GestaltEdit 适配运行时 App Group 选择。
// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 huamidev
#import <Foundation/Foundation.h>
NS_ASSUME_NONNULL_BEGIN
@interface GXEntitlementsReader : NSObject
/// YES when the current process is hosted inside LiveContainer / LiveProcess.
+ (BOOL)isRunningInLiveContainer;
/// LiveContainer's active App Group identifier, or nil outside LiveContainer.
+ (nullable NSString *)liveContainerActiveAppGroup;
/// LiveContainer's active App Group container path, or nil outside LiveContainer.
+ (nullable NSString *)liveContainerAppGroupPath;
/// Resolves a usable container from this process's actual signed App Groups.
+ (nullable NSString *)usableAppGroup;
/// All accessible signed groups, so the app can find files sent by its extension.
+ (NSArray<NSString *> *)usableAppGroups;
/// Bounded Mach-O/XML-signature parser, also usable with fixture data.
+ (nullable NSDictionary *)entitlementsInMachOData:(NSData *)data;
@end
NS_ASSUME_NONNULL_END
