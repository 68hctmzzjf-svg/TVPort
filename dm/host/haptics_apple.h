// Shared Core Haptics output for the Mac and iOS front ends. Configure routes before guest boot.
#pragma once
#import <GameController/GameController.h>
#include "hle_haptics.h"
void dm_haptics_apple_init(void);
void dm_haptics_apple_controller(int player, GCController *controller);
void dm_haptics_apple_remote(int player, int connected);
void dm_haptics_apple_set_remote_sink(void (*sink)(int player, float lo, float hi));
void dm_haptics_apple_shutdown(void);
