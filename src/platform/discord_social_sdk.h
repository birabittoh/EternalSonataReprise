// Discord Rich Presence on every platform that has it. The SDK declares
// rex::discord_rpc on Android too but only implements it on desktop (IPC);
// on Android discord_social_sdk.cpp implements it with Discord's Social SDK,
// built with ES_DISCORD_SOCIAL_SDK (CMake ES_DISCORD_SOCIAL_SDK_AAR).
#pragma once

#include <rex/discord_rpc.h>
#include <rex/platform.h>

#ifndef ES_DISCORD_SOCIAL_SDK
#define ES_DISCORD_SOCIAL_SDK 0
#endif

#define ES_DISCORD_RPC \
  (REX_PLATFORM_WIN32 || REX_PLATFORM_GNU_LINUX || (REX_PLATFORM_ANDROID && ES_DISCORD_SOCIAL_SDK))
