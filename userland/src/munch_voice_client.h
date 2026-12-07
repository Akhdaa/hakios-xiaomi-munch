/*
 * SPDX-License-Identifier: MIT
 * Phone/CallKit handoff follows JopangJovan/hackios-xnu-kernel-umi.
 */
#import <Foundation/Foundation.h>

#define MUNCH_VOICE_SERVICE @"com.hakios.munch.voice"

@protocol MunchVoiceClient
- (void)startCall:(NSString *)dialString reply:(void (^)(int))reply;
@end
