#include <assert.h>
#include <stdio.h>
#include "ios_audio_channels.h"

int main(void) {
    // Default (unset): always stereo, even on 6ch / 8ch Sonos eARC routes (#3826)
    dm_ios_audio_channel_plan p = dm_ios_audio_channel_plan_for(6, 6, 0, NULL);
    assert(p.want == 2 && p.capped == 1 && p.set_preferred == 1 && !p.from_env && !p.invalid_env);
    p = dm_ios_audio_channel_plan_for(8, 2, 2, NULL);
    assert(p.want == 2 && p.capped == 1 && p.set_preferred == 0);

    // Explicit DM_AUDIO_CHANNELS=6 on a 6ch or 8ch Sonos eARC route: 6ch!
    p = dm_ios_audio_channel_plan_for(6, 2, 2, "6");
    assert(p.want == 6 && p.capped == 0 && p.set_preferred == 1 && p.from_env == 1);
    p = dm_ios_audio_channel_plan_for(8, 6, 6, "6");
    assert(p.want == 6 && p.capped == 0 && p.set_preferred == 0 && p.from_env == 1);
    // Explicit DM_AUDIO_CHANNELS=6 on a stereo-only route (e.g. AirPods): safe stereo fallback
    p = dm_ios_audio_channel_plan_for(2, 2, 2, "6");
    assert(p.want == 2 && p.capped == 0 && p.set_preferred == 0 && p.from_env == 1);

    // Explicit DM_AUDIO_CHANNELS=auto / 0: allows 6ch on >=6ch routes
    p = dm_ios_audio_channel_plan_for(6, 2, 2, "auto");
    assert(p.want == 6 && p.capped == 0 && p.set_preferred == 1 && p.from_env == 1);
    p = dm_ios_audio_channel_plan_for(6, 6, 6, "0");
    assert(p.want == 6 && p.capped == 0 && p.set_preferred == 0 && p.from_env == 1);

    // Explicit DM_AUDIO_CHANNELS=2: stereo even on 6ch route
    p = dm_ios_audio_channel_plan_for(6, 6, 6, "2");
    assert(p.want == 2 && p.capped == 1 && p.set_preferred == 1 && p.from_env == 1);

    // Invalid env falls back to stereo and sets invalid_env
    p = dm_ios_audio_channel_plan_for(6, 2, 2, "7.1");
    assert(p.want == 2 && p.capped == 1 && p.invalid_env == 1 && !p.from_env);

    // Zero route_max: no-op
    p = dm_ios_audio_channel_plan_for(0, 0, 0, "6");
    assert(p.want == 0 && p.set_preferred == 0);

    // Apple TV 4K HDMIOutput keeps outputNumberOfChannels=32 even after setPreferredOutputNumberOfChannels:2:
    // effective output channels must clamp to policy (2 when unset/"2", 6 when "6"/"auto", 2 on stereo routes).
    assert(dm_ios_effective_output_channels(32, 32, 2, NULL) == 2);
    assert(dm_ios_effective_output_channels(32, 32, 2, "2") == 2);
    assert(dm_ios_effective_output_channels(32, 32, 6, "6") == 6);
    assert(dm_ios_effective_output_channels(32, 32, 6, "auto") == 6);
    assert(dm_ios_effective_output_channels(2, 2, 2, "6") == 2);
    assert(dm_ios_effective_output_channels(1, 1, 1, NULL) == 1);

    puts("t_ios_audio_channels: all assertions passed");
    return 0;
}
