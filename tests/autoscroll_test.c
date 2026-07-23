#include "../src/autoscroll.h"

#include <assert.h>

static struct autoscroll_config
config(void)
{
        return (struct autoscroll_config){
                .dead_zone_counts = 1,
                .rate_q = AUTOSCROLL_RATE_SCALE,
                .max_rate_q = 5 * AUTOSCROLL_RATE_SCALE,
        };
}

int
main(void)
{
        struct autoscroll state;
        struct autoscroll_output output;

        autoscroll_init(&state, config());
        autoscroll_press(&state);
        assert(!autoscroll_motion(&state, 1, 1));
        output = autoscroll_tick(&state, AUTOSCROLL_NSEC_PER_SEC);
        assert(output.vertical_hires == 0 && output.horizontal_hires == 0);

        assert(autoscroll_motion(&state, 1, 2));
        output = autoscroll_tick(&state, AUTOSCROLL_NSEC_PER_SEC);
        assert(output.horizontal_hires == 120);
        assert(output.vertical_hires == -480);
        assert(output.horizontal_detents == 1);
        assert(output.vertical_detents == -4);

        autoscroll_stop(&state);
        autoscroll_press(&state);
        assert(!autoscroll_release(&state));

        autoscroll_start(&state);
        autoscroll_motion(&state, -2, -3);
        output = autoscroll_tick(&state, AUTOSCROLL_NSEC_PER_SEC);
        assert(output.horizontal_detents == -1);
        assert(output.vertical_detents == 4);

        autoscroll_stop(&state);
        autoscroll_start(&state);
        autoscroll_motion(&state, 2, 0);
        output = autoscroll_tick(&state, AUTOSCROLL_NSEC_PER_SEC / 120);
        assert(output.horizontal_hires == 0);
        output = autoscroll_tick(&state, AUTOSCROLL_NSEC_PER_SEC / 120);
        assert(output.horizontal_hires == 1);

        autoscroll_stop(&state);
        output = autoscroll_tick(&state, AUTOSCROLL_NSEC_PER_SEC);
        assert(output.vertical_hires == 0 && output.horizontal_hires == 0);
        return 0;
}
