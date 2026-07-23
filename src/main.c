#define _GNU_SOURCE

#include "autoscroll.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define NBITS(last) (((last) + BITS_PER_LONG) / BITS_PER_LONG)
#define TICK_NS (AUTOSCROLL_NSEC_PER_SEC / 60)

struct app {
        int source_fd;
        int uinput_fd;
        int timer_fd;
        bool virtual_created;
        bool grabbed;
        bool dropping;
        bool packet_dirty;
        unsigned int forwarded_buttons;
        int64_t last_tick_ns;
        struct autoscroll scroll;
};

struct mouse_info {
        unsigned long event_bits[NBITS(EV_MAX + 1)];
        unsigned long rel_bits[NBITS(REL_MAX + 1)];
        unsigned long key_bits[NBITS(KEY_MAX + 1)];
        struct input_id id;
        char name[UINPUT_MAX_NAME_SIZE];
        char phys[256];
};

static volatile sig_atomic_t stop_requested;

static void
on_signal(int signal)
{
        (void)signal;
        stop_requested = 1;
}

static bool
has_bit(const unsigned long *bits, unsigned int code)
{
        return (bits[code / BITS_PER_LONG] >> (code % BITS_PER_LONG)) & 1UL;
}

static bool
mouse_button_code(unsigned int code)
{
        return code >= BTN_LEFT && code <= BTN_TASK;
}

static unsigned int
button_flag(unsigned int code)
{
        return 1U << (code - BTN_LEFT);
}

static int
emit_event(int fd, unsigned short type, unsigned short code, int value)
{
        struct input_event event = {
                .type = type,
                .code = code,
                .value = value,
        };
        ssize_t written;

        written = write(fd, &event, sizeof(event));
        return written == (ssize_t)sizeof(event) ? 0 : -1;
}

static int
report(int fd)
{
        return emit_event(fd, EV_SYN, SYN_REPORT, 0);
}

static int64_t
now_ns(void)
{
        struct timespec now;

        if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
                return -1;
        return (int64_t)now.tv_sec * AUTOSCROLL_NSEC_PER_SEC + now.tv_nsec;
}

static int
set_timer(int timer_fd, bool enabled)
{
        struct itimerspec timer = { 0 };

        if (enabled) {
                timer.it_value.tv_nsec = TICK_NS;
                timer.it_interval.tv_nsec = TICK_NS;
        }
        return timerfd_settime(timer_fd, 0, &timer, NULL);
}

static int
start_scroll(struct app *app)
{
        app->last_tick_ns = now_ns();
        if (app->last_tick_ns < 0)
                return -1;
        return set_timer(app->timer_fd, true);
}

static int
stop_scroll(struct app *app)
{
        autoscroll_stop(&app->scroll);
        return set_timer(app->timer_fd, false);
}

static int
emit_middle_click(struct app *app)
{
        if (app->packet_dirty) {
                app->packet_dirty = false;
                if (report(app->uinput_fd) < 0)
                        return -1;
        }
        if (emit_event(app->uinput_fd, EV_KEY, BTN_MIDDLE, 1) < 0 ||
            report(app->uinput_fd) < 0 ||
            emit_event(app->uinput_fd, EV_KEY, BTN_MIDDLE, 0) < 0)
                return -1;
        return report(app->uinput_fd);
}

static bool
forward_rel_code(unsigned int code)
{
        return code == REL_X || code == REL_Y || code == REL_WHEEL ||
               code == REL_HWHEEL || code == REL_WHEEL_HI_RES ||
               code == REL_HWHEEL_HI_RES;
}

static int
sync_buttons(struct app *app)
{
        unsigned long keys[NBITS(KEY_MAX + 1)] = { 0 };
        unsigned int code;
        bool changed = false;

        if (ioctl(app->source_fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
                return -1;
        for (code = BTN_LEFT; code <= BTN_TASK; code++) {
                unsigned int flag = button_flag(code);
                bool wanted = code != BTN_MIDDLE && has_bit(keys, code);
                bool sent = (app->forwarded_buttons & flag) != 0;

                if (wanted == sent)
                        continue;
                if (emit_event(app->uinput_fd, EV_KEY, code, wanted) < 0)
                        return -1;
                if (wanted)
                        app->forwarded_buttons |= flag;
                else
                        app->forwarded_buttons &= ~flag;
                changed = true;
        }
        if (changed && report(app->uinput_fd) < 0)
                return -1;
        if (has_bit(keys, BTN_MIDDLE)) {
                autoscroll_press(&app->scroll);
                return 0;
        }
        return stop_scroll(app);
}

static int
process_source_event(struct app *app, const struct input_event *event)
{
        if (app->dropping) {
                if (event->type == EV_SYN && event->code == SYN_REPORT) {
                        app->dropping = false;
                        return sync_buttons(app);
                }
                return 0;
        }

        if (event->type == EV_SYN) {
                if (event->code == SYN_DROPPED) {
                        if (app->packet_dirty && report(app->uinput_fd) < 0)
                                return -1;
                        app->packet_dirty = false;
                        app->dropping = true;
                        return stop_scroll(app);
                }
                if (event->code == SYN_REPORT && app->packet_dirty) {
                        app->packet_dirty = false;
                        return report(app->uinput_fd);
                }
                return 0;
        }

        if (event->type == EV_KEY && event->code == BTN_MIDDLE) {
                if (event->value) {
                        autoscroll_press(&app->scroll);
                        return 0;
                }
                if (!app->scroll.middle_down)
                        return 0;
                if (autoscroll_release(&app->scroll))
                        return set_timer(app->timer_fd, false);
                if (set_timer(app->timer_fd, false) < 0)
                        return -1;
                return emit_middle_click(app);
        }
        if (event->type == EV_REL && (event->code == REL_X || event->code == REL_Y)) {
                if (autoscroll_motion(&app->scroll,
                                      event->code == REL_X ? event->value : 0,
                                      event->code == REL_Y ? event->value : 0) &&
                    start_scroll(app) < 0)
                        return -1;
        }
        if (event->type == EV_REL && forward_rel_code(event->code)) {
                if (emit_event(app->uinput_fd, event->type, event->code, event->value) < 0)
                        return -1;
                app->packet_dirty = true;
                return 0;
        }
        if (event->type == EV_KEY && mouse_button_code(event->code)) {
                unsigned int flag = button_flag(event->code);

                if (emit_event(app->uinput_fd, event->type, event->code, event->value) < 0)
                        return -1;
                if (event->value)
                        app->forwarded_buttons |= flag;
                else
                        app->forwarded_buttons &= ~flag;
                app->packet_dirty = true;
        }
        return 0;
}

static int
emit_scroll(struct app *app, struct autoscroll_output output)
{
        bool emitted = false;

        if (output.vertical_hires) {
                if (emit_event(app->uinput_fd, EV_REL, REL_WHEEL_HI_RES,
                               output.vertical_hires) < 0)
                        return -1;
                emitted = true;
        }
        if (output.horizontal_hires) {
                if (emit_event(app->uinput_fd, EV_REL, REL_HWHEEL_HI_RES,
                               output.horizontal_hires) < 0)
                        return -1;
                emitted = true;
        }
        if (output.vertical_detents) {
                if (emit_event(app->uinput_fd, EV_REL, REL_WHEEL,
                               output.vertical_detents) < 0)
                        return -1;
                emitted = true;
        }
        if (output.horizontal_detents) {
                if (emit_event(app->uinput_fd, EV_REL, REL_HWHEEL,
                               output.horizontal_detents) < 0)
                        return -1;
                emitted = true;
        }
        return emitted ? report(app->uinput_fd) : 0;
}

static int
process_timer(struct app *app)
{
        uint64_t expirations;
        int64_t now;
        int64_t elapsed;
        ssize_t read_size;

        read_size = read(app->timer_fd, &expirations, sizeof(expirations));
        if (read_size != (ssize_t)sizeof(expirations))
                return -1;
        if (!app->scroll.held)
                return 0;
        now = now_ns();
        if (now < 0)
                return -1;
        elapsed = now - app->last_tick_ns;
        app->last_tick_ns = now;
        if (elapsed > TICK_NS)
                elapsed = TICK_NS;
        return emit_scroll(app, autoscroll_tick(&app->scroll, elapsed));
}

static int
inspect_mouse(int fd, struct mouse_info *mouse)
{
        *mouse = (struct mouse_info){ 0 };
        if (ioctl(fd, EVIOCGID, &mouse->id) < 0 ||
            ioctl(fd, EVIOCGNAME(sizeof(mouse->name)), mouse->name) < 0 ||
            ioctl(fd, EVIOCGBIT(0, NBITS(EV_MAX + 1) * sizeof(unsigned long)),
                  mouse->event_bits) < 0 ||
            ioctl(fd, EVIOCGBIT(EV_REL,
                                 NBITS(REL_MAX + 1) * sizeof(unsigned long)),
                  mouse->rel_bits) < 0 ||
            ioctl(fd, EVIOCGBIT(EV_KEY,
                                 NBITS(KEY_MAX + 1) * sizeof(unsigned long)),
                  mouse->key_bits) < 0)
                return -1;
        (void)ioctl(fd, EVIOCGPHYS(sizeof(mouse->phys)), mouse->phys);
        if (!has_bit(mouse->event_bits, EV_REL) ||
            has_bit(mouse->event_bits, EV_ABS) ||
            !has_bit(mouse->rel_bits, REL_X) ||
            !has_bit(mouse->rel_bits, REL_Y) ||
            !has_bit(mouse->key_bits, BTN_MIDDLE) ||
            strncmp(mouse->phys, "held-autoscroll:", 18) == 0)
                return 0;
        return 1;
}

static int
run_all_mice(int argc, char **argv)
{
        glob_t paths = { 0 };
        pid_t *children;
        size_t child_count = 0;
        size_t index;
        int result = 0;

        if (glob("/dev/input/by-id/*-event-mouse", 0, NULL, &paths) != 0 &&
            glob("/dev/input/event*", 0, NULL, &paths) != 0) {
                fputs("held-autoscroll: no input event devices found\n", stderr);
                return 1;
        }
        /* one worker per mouse; build a shared merger only if process count matters. */
        children = calloc(paths.gl_pathc, sizeof(*children));
        if (!children) {
                perror("held-autoscroll: allocate child list");
                globfree(&paths);
                return 1;
        }
        for (index = 0; index < paths.gl_pathc; index++) {
                char **child_argv;
                struct mouse_info mouse;
                int fd;
                int argument;
                int child_argument = 0;
                pid_t child;

                fd = open(paths.gl_pathv[index], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
                if (fd < 0)
                        continue;
                if (inspect_mouse(fd, &mouse) != 1) {
                        (void)close(fd);
                        continue;
                }
                (void)close(fd);
                child_argv = calloc((size_t)argc + 3, sizeof(*child_argv));
                if (!child_argv) {
                        perror("held-autoscroll: allocate child arguments");
                        result = 1;
                        break;
                }
                child_argv[child_argument++] = argv[0];
                for (argument = 1; argument < argc; argument++)
                        child_argv[child_argument++] = argv[argument];
                child_argv[child_argument++] = "--device";
                child_argv[child_argument++] = paths.gl_pathv[index];
                child = fork();
                if (child == 0) {
                        execvp(argv[0], child_argv);
                        perror("held-autoscroll: start mouse worker");
                        _exit(127);
                }
                free(child_argv);
                if (child < 0) {
                        perror("held-autoscroll: start mouse worker");
                        result = 1;
                        break;
                }
                children[child_count++] = child;
        }
        if (!child_count && !result) {
                fputs("held-autoscroll: no supported relative mice found\n", stderr);
                result = 1;
        }
        for (index = 0; index < child_count; index++) {
                int status;

                if (waitpid(children[index], &status, 0) < 0 || !WIFEXITED(status) ||
                    WEXITSTATUS(status) != 0)
                        result = 1;
        }
        free(children);
        globfree(&paths);
        return result;
}

static int
create_virtual_device(struct app *app, const char *source_name,
                      const char *source_phys, const struct input_id *source_id,
                      const unsigned long *key_bits)
{
        static const unsigned short rel_codes[] = {
                REL_X, REL_Y, REL_WHEEL, REL_HWHEEL,
                REL_WHEEL_HI_RES, REL_HWHEEL_HI_RES,
        };
        struct uinput_setup setup = { 0 };
        char virtual_phys[256];
        size_t i;
        unsigned int code;

        if (ioctl(app->uinput_fd, UI_SET_EVBIT, EV_KEY) < 0 ||
            ioctl(app->uinput_fd, UI_SET_EVBIT, EV_REL) < 0 ||
            ioctl(app->uinput_fd, UI_SET_PROPBIT, INPUT_PROP_POINTER) < 0)
                return -1;
        for (i = 0; i < sizeof(rel_codes) / sizeof(rel_codes[0]); i++)
                if (ioctl(app->uinput_fd, UI_SET_RELBIT, rel_codes[i]) < 0)
                        return -1;
        for (code = BTN_LEFT; code <= BTN_TASK; code++)
                if (has_bit(key_bits, code) &&
                    ioctl(app->uinput_fd, UI_SET_KEYBIT, code) < 0)
                        return -1;
        setup.id = *source_id;
        snprintf(setup.name, sizeof(setup.name), "%s", source_name);
        snprintf(virtual_phys, sizeof(virtual_phys), "held-autoscroll:%.238s", source_phys);
        if (ioctl(app->uinput_fd, UI_SET_PHYS, virtual_phys) < 0)
                return -1;
        if (ioctl(app->uinput_fd, UI_DEV_SETUP, &setup) < 0 ||
            ioctl(app->uinput_fd, UI_DEV_CREATE) < 0)
                return -1;
        app->virtual_created = true;
        return 0;
}

static bool
button_is_down(int fd)
{
        unsigned long keys[NBITS(KEY_MAX + 1)] = { 0 };
        unsigned int code;

        if (ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
                return true;
        for (code = BTN_LEFT; code <= BTN_TASK; code++)
                if (has_bit(keys, code))
                        return true;
        return false;
}

static void
cleanup(struct app *app)
{
        unsigned int code;
        bool released = false;

        if (app->uinput_fd >= 0) {
                for (code = BTN_LEFT; code <= BTN_TASK; code++) {
                        unsigned int flag = button_flag(code);

                        if (!(app->forwarded_buttons & flag))
                                continue;
                        (void)emit_event(app->uinput_fd, EV_KEY, code, 0);
                        released = true;
                }
                if (released)
                        (void)report(app->uinput_fd);
        }
        if (app->grabbed)
                (void)ioctl(app->source_fd, EVIOCGRAB, 0);
        if (app->virtual_created)
                (void)ioctl(app->uinput_fd, UI_DEV_DESTROY);
        if (app->timer_fd >= 0)
                (void)close(app->timer_fd);
        if (app->uinput_fd >= 0)
                (void)close(app->uinput_fd);
        if (app->source_fd >= 0)
                (void)close(app->source_fd);
}

static void
usage(const char *program)
{
        fprintf(stderr,
                "Usage: %s [options]\n"
                "       %s --device /dev/input/by-id/... [options]\n"
                "Options:\n"
                "  --dead-zone-counts N          default: 8\n"
                "  --rate N                      detents/s/count^2, default: 0.005\n"
                "  --max-detents-per-second N    default: 100\n",
                program, program);
}

static bool
parse_integer(const char *text, int64_t minimum, int64_t maximum, int64_t *value)
{
        char *end;
        long long parsed;

        errno = 0;
        parsed = strtoll(text, &end, 10);
        if (errno || *text == '\0' || *end != '\0' || parsed < minimum || parsed > maximum)
                return false;
        *value = parsed;
        return true;
}

static bool
parse_rate(const char *text, int64_t *rate_q)
{
        char *end;
        double parsed;

        errno = 0;
        parsed = strtod(text, &end);
        if (errno || *text == '\0' || *end != '\0' || parsed <= 0.0 || parsed > 1000.0)
                return false;
        *rate_q = (int64_t)(parsed * AUTOSCROLL_RATE_SCALE + 0.5);
        return *rate_q > 0;
}

int
main(int argc, char **argv)
{
        struct mouse_info mouse;
        struct autoscroll_config config = {
                .dead_zone_counts = 8,
                .rate_q = 5000,
                .max_rate_q = 100 * AUTOSCROLL_RATE_SCALE,
        };
        struct epoll_event event;
        struct epoll_event events[2];
        struct sigaction action = { .sa_handler = on_signal };
        struct app app = { .source_fd = -1, .uinput_fd = -1, .timer_fd = -1 };
        const char *device = NULL;
        int epoll_fd = -1;
        int exit_code = 1;
        int index;
        int inspection;

        for (index = 1; index < argc; index++) {
                if (!strcmp(argv[index], "--help")) {
                        usage(argv[0]);
                        return 0;
                }
                if (index + 1 >= argc) {
                        usage(argv[0]);
                        return 2;
                }
                if (!strcmp(argv[index], "--device"))
                        device = argv[++index];
                else if (!strcmp(argv[index], "--dead-zone-counts") &&
                         parse_integer(argv[index + 1], 0, 1000000,
                                       &config.dead_zone_counts))
                        index++;
                else if (!strcmp(argv[index], "--rate") &&
                         parse_rate(argv[index + 1], &config.rate_q))
                        index++;
                else if (!strcmp(argv[index], "--max-detents-per-second") &&
                         parse_integer(argv[index + 1], 1, 1000, &config.max_rate_q)) {
                        config.max_rate_q *= AUTOSCROLL_RATE_SCALE;
                        index++;
                } else {
                        usage(argv[0]);
                        return 2;
                }
        }
        if (!device)
                return run_all_mice(argc, argv);
        app.source_fd = open(device, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (app.source_fd < 0) {
                perror("held-autoscroll: open mouse");
                goto out;
        }
        inspection = inspect_mouse(app.source_fd, &mouse);
        if (inspection < 0) {
                perror("held-autoscroll: inspect mouse");
                goto out;
        }
        if (inspection == 0) {
                fputs("held-autoscroll: device is not a supported relative mouse\n", stderr);
                goto out;
        }
        if (button_is_down(app.source_fd)) {
                fputs("held-autoscroll: release all mouse buttons before starting\n", stderr);
                goto out;
        }
        app.uinput_fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (app.uinput_fd < 0) {
                if (errno == ENOENT)
                        fputs("held-autoscroll: /dev/uinput is unavailable; load the uinput module\n", stderr);
                else
                        perror("held-autoscroll: open /dev/uinput");
                goto out;
        }
        if (create_virtual_device(&app, mouse.name, mouse.phys, &mouse.id,
                                  mouse.key_bits) < 0) {
                perror("held-autoscroll: create virtual mouse");
                goto out;
        }
        /* fixes settle delay; add udev readiness only if a compositor misses early events. */
        (void)nanosleep(&(struct timespec){ .tv_nsec = 250000000L }, NULL);
        if (button_is_down(app.source_fd)) {
                fputs("held-autoscroll: release all mouse buttons before starting\n", stderr);
                goto out;
        }
        if (ioctl(app.source_fd, EVIOCGRAB, 1) < 0) {
                perror("held-autoscroll: grab mouse");
                goto out;
        }
        app.grabbed = true;
        app.timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (app.timer_fd < 0) {
                perror("held-autoscroll: create timer");
                goto out;
        }
        autoscroll_init(&app.scroll, config);
        if (sigaction(SIGINT, &action, NULL) < 0 || sigaction(SIGTERM, &action, NULL) < 0 ||
            sigaction(SIGHUP, &action, NULL) < 0) {
                perror("held-autoscroll: install signal handler");
                goto out;
        }
        epoll_fd = epoll_create1(EPOLL_CLOEXEC);
        if (epoll_fd < 0) {
                perror("held-autoscroll: create event loop");
                goto out;
        }
        event.events = EPOLLIN;
        event.data.u32 = 1;
        if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, app.source_fd, &event) < 0) {
                perror("held-autoscroll: watch mouse");
                goto out;
        }
        event.data.u32 = 2;
        if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, app.timer_fd, &event) < 0) {
                perror("held-autoscroll: watch timer");
                goto out;
        }
        while (!stop_requested) {
                int count = epoll_wait(epoll_fd, events, 2, -1);

                if (count < 0) {
                        if (errno == EINTR)
                                continue;
                        perror("held-autoscroll: wait for input");
                        goto out;
                }
                for (index = 0; index < count; index++) {
                        if (events[index].data.u32 == 2) {
                                if (process_timer(&app) < 0) {
                                        perror("held-autoscroll: emit scroll");
                                        goto out;
                                }
                                continue;
                        }
                        for (;;) {
                                struct input_event source_event;
                                ssize_t read_size = read(app.source_fd, &source_event,
                                                        sizeof(source_event));

                                if (read_size == (ssize_t)sizeof(source_event)) {
                                        if (process_source_event(&app, &source_event) < 0) {
                                                perror("held-autoscroll: forward mouse event");
                                                goto out;
                                        }
                                        continue;
                                }
                                if (read_size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                                        break;
                                if (read_size < 0)
                                        perror("held-autoscroll: read mouse");
                                else
                                        fputs("held-autoscroll: mouse disconnected\n", stderr);
                                goto out;
                        }
                }
        }
        exit_code = 0;
out:
        if (epoll_fd >= 0)
                (void)close(epoll_fd);
        cleanup(&app);
        return exit_code;
}
