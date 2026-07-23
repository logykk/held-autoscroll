#include "autoscroll.h"

#include <limits.h>
#include <stdlib.h>

static int64_t
axis_numerator(const struct autoscroll_config *config, int64_t offset,
               int64_t elapsed_ns, int direction)
{
        __int128 outside;
        __int128 rate_q;
        __int128 numerator;
        int sign = 1;

        if (offset == INT64_MIN) {
                offset = INT64_MAX;
                sign = -1;
        } else if (offset < 0) {
                offset = -offset;
                sign = -1;
        }
        if (offset <= config->dead_zone_counts)
                return 0;

        outside = offset - config->dead_zone_counts;
        rate_q = (__int128)config->rate_q * outside * outside;
        if (rate_q > config->max_rate_q)
                rate_q = config->max_rate_q;
        numerator = rate_q * elapsed_ns * 120;
        if (numerator > INT64_MAX)
                return direction * sign * INT64_MAX;
        return direction * sign * (int64_t)numerator;
}

static int32_t
take_units(int64_t *fraction, int64_t units)
{
        const int64_t denominator = AUTOSCROLL_RATE_SCALE * AUTOSCROLL_NSEC_PER_SEC;
        int64_t whole;

        *fraction += units;
        whole = *fraction / denominator;
        *fraction -= whole * denominator;
        return (int32_t)whole;
}

static int32_t
take_detents(int64_t *fraction, int32_t units)
{
        int64_t whole;

        *fraction += units;
        whole = *fraction / 120;
        *fraction -= whole * 120;
        return (int32_t)whole;
}

void
autoscroll_init(struct autoscroll *state, struct autoscroll_config config)
{
        *state = (struct autoscroll){ .config = config };
}

void
autoscroll_start(struct autoscroll *state)
{
        autoscroll_press(state);
        state->held = true;
}

void
autoscroll_press(struct autoscroll *state)
{
        state->middle_down = true;
        state->held = false;
        state->offset_x = 0;
        state->offset_y = 0;
        state->vertical_fraction = 0;
        state->horizontal_fraction = 0;
        state->vertical_detent_fraction = 0;
        state->horizontal_detent_fraction = 0;
}

void
autoscroll_stop(struct autoscroll *state)
{
        state->middle_down = false;
        state->held = false;
        state->offset_x = 0;
        state->offset_y = 0;
        state->vertical_fraction = 0;
        state->horizontal_fraction = 0;
        state->vertical_detent_fraction = 0;
        state->horizontal_detent_fraction = 0;
}

bool
autoscroll_motion(struct autoscroll *state, int x, int y)
{
        if (!state->middle_down)
                return false;
        state->offset_x += x;
        state->offset_y += y;
        if (!state->held &&
            (llabs(state->offset_x) > state->config.dead_zone_counts ||
             llabs(state->offset_y) > state->config.dead_zone_counts)) {
                state->held = true;
                return true;
        }
        return false;
}

bool
autoscroll_release(struct autoscroll *state)
{
        bool was_held = state->held;

        autoscroll_stop(state);
        return was_held;
}

struct autoscroll_output
autoscroll_tick(struct autoscroll *state, int64_t elapsed_ns)
{
        struct autoscroll_output output = { 0 };
        int64_t vertical;
        int64_t horizontal;

        if (!state->held || elapsed_ns <= 0)
                return output;

        horizontal = axis_numerator(&state->config, state->offset_x, elapsed_ns, 1);
        vertical = axis_numerator(&state->config, state->offset_y, elapsed_ns, -1);
        output.horizontal_hires = take_units(&state->horizontal_fraction, horizontal);
        output.vertical_hires = take_units(&state->vertical_fraction, vertical);
        output.horizontal_detents = take_detents(&state->horizontal_detent_fraction,
                                                  output.horizontal_hires);
        output.vertical_detents = take_detents(&state->vertical_detent_fraction,
                                                output.vertical_hires);
        return output;
}
