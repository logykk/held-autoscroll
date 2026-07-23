#ifndef AUTOSCROLL_H
#define AUTOSCROLL_H

#include <stdbool.h>
#include <stdint.h>

#define AUTOSCROLL_RATE_SCALE 1000000LL
#define AUTOSCROLL_NSEC_PER_SEC 1000000000LL

struct autoscroll_config {
        int64_t dead_zone_counts;
        int64_t rate_q;
        int64_t max_rate_q;
};

struct autoscroll_output {
        int32_t vertical_hires;
        int32_t horizontal_hires;
        int32_t vertical_detents;
        int32_t horizontal_detents;
};

struct autoscroll {
        struct autoscroll_config config;
        bool middle_down;
        bool held;
        int64_t offset_x;
        int64_t offset_y;
        int64_t vertical_fraction;
        int64_t horizontal_fraction;
        int64_t vertical_detent_fraction;
        int64_t horizontal_detent_fraction;
};

void autoscroll_init(struct autoscroll *state,
                     struct autoscroll_config config);
void autoscroll_start(struct autoscroll *state);
void autoscroll_stop(struct autoscroll *state);
void autoscroll_press(struct autoscroll *state);
bool autoscroll_release(struct autoscroll *state);
bool autoscroll_motion(struct autoscroll *state, int x, int y);
struct autoscroll_output autoscroll_tick(struct autoscroll *state,
                                         int64_t elapsed_ns);

#endif
