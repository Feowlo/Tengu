#include "radio_input.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#define INPUT_QUEUE_SIZE 64U
#define PAD_SAMPLE_SIZE 120U
#define PAD_SAMPLE_CAPACITY 64
#define PAD_BUTTON_INTERCEPTED UINT32_C(0x80000000)
/* The stick: pushed this far out it is a press, and one press until it is well back again. A light touch hovers round
   the first of them, and with one limit for both each tremble was another press. */
#define STICK_PRESS 72
#define STICK_RELEASE 36
#define STICK_TURN 28 /* to turn a held stick into another direction that one leads by this much */
#define BOUNCE_MS UINT64_C(70) /* no new press this soon after a release: a stick let go swings past its middle, a button bounces */
#define STICK_REPEAT_DELAY_MS UINT64_C(500)
#define STICK_REPEAT_MS UINT64_C(110)
#define MAX_PLAYERS 4U
#define USER_SCAN_MS UINT64_C(500)

typedef struct {
    uint32_t button;
    radio_input_key_t key;
} button_map_t;

/* Signed-in users; unused entries are -1. */
typedef struct {
    int32_t user_id[4];
} login_user_list_t;

extern int scePadInit(void);
extern int scePadOpen(int32_t user_id, int32_t port_type, int32_t index,
                      const void * param);
extern int scePadClose(int32_t handle);
extern int scePadRead(int32_t handle, void * data, int32_t num);
extern int scePadReadState(int32_t handle, void * data);
extern int scePadGetHandle(int32_t user_id, int32_t port_type, int32_t index);
extern int sceUserServiceGetLoginUserIdList(login_user_list_t * list);
extern int sceUserServiceInitialize(void * init_params);
extern int sceUserServiceGetInitialUser(int32_t * user_id);
extern int sceUserServiceTerminate(void);

static const button_map_t buttons[] = {
    {UINT32_C(0x00004000), RADIO_INPUT_CROSS},
    {UINT32_C(0x00002000), RADIO_INPUT_CIRCLE},
    {UINT32_C(0x00008000), RADIO_INPUT_SQUARE},
    {UINT32_C(0x00001000), RADIO_INPUT_TRIANGLE},
    {UINT32_C(0x00000008), RADIO_INPUT_OPTIONS},
    {UINT32_C(0x00000400), RADIO_INPUT_L1},
    {UINT32_C(0x00000800), RADIO_INPUT_R1},
    {UINT32_C(0x00000010), RADIO_INPUT_UP},
    {UINT32_C(0x00000040), RADIO_INPUT_DOWN},
    {UINT32_C(0x00000080), RADIO_INPUT_LEFT},
    {UINT32_C(0x00000020), RADIO_INPUT_RIGHT},
    {UINT32_C(0x00000100), RADIO_INPUT_L2},
    {UINT32_C(0x00000200), RADIO_INPUT_R2},
    {UINT32_C(0x00100000), RADIO_INPUT_TOUCHPAD},
};

static radio_input_event_t queue[INPUT_QUEUE_SIZE];
static unsigned char samples[PAD_SAMPLE_CAPACITY][PAD_SAMPLE_SIZE];
static unsigned queue_read;
static unsigned queue_write;
static uint32_t button_state;
static int analog_key = -1;
static uint64_t analog_repeat_at;
static uint64_t analog_released_at;
static uint64_t direction_released_at[RADIO_INPUT_COUNT];
/* A held L1 or R1 repeats like the stick (the Game files browser pages with them). */
static int shoulder_key = -1;
static uint64_t shoulder_repeat_at;
/* So does a held D-pad direction: the last one pressed. */
static int dpad_key = -1;
static uint64_t dpad_repeat_at;
static int32_t pad_handle = -1;
static bool owns_user_service;
/* Every signed-in user's controller, for the home screen's controller display. Player 1 (slot 0)
   drives the menu; the other slots only tell whether their controller is connected. */
static int32_t player_user[MAX_PLAYERS] = {-1, -1, -1, -1};
static int32_t player_handle[MAX_PLAYERS] = {-1, -1, -1, -1};
static unsigned connected_players;
static uint64_t user_scan_at;

static uint64_t monotonic_milliseconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * UINT64_C(1000) + (uint64_t)now.tv_nsec / UINT64_C(1000000);
}

static bool is_direction(radio_input_key_t key)
{
    return key == RADIO_INPUT_UP || key == RADIO_INPUT_DOWN ||
        key == RADIO_INPUT_LEFT || key == RADIO_INPUT_RIGHT;
}

/* The direction the stick is pushed in, or -1; `held` is the one it was in. */
static int stick_direction(uint8_t x, uint8_t y, int held)
{
    const int horizontal = (int)x - 128, vertical = (int)y - 128;
    const int across = horizontal < 0 ? -horizontal : horizontal;
    const int along = vertical < 0 ? -vertical : vertical;
    const int size = across > along ? across : along, lead = across > along ? across - along : along - across;
    const int now = across > along ? (horizontal < 0 ? RADIO_INPUT_LEFT : RADIO_INPUT_RIGHT) :
        (vertical < 0 ? RADIO_INPUT_UP : RADIO_INPUT_DOWN);
    if(held < 0) return size >= STICK_PRESS ? now : -1;
    if(now == held) return size >= STICK_RELEASE ? held : -1;
    if(size >= STICK_PRESS && lead >= STICK_TURN) return now;
    const int left = held == RADIO_INPUT_LEFT ? -horizontal : held == RADIO_INPUT_RIGHT ? horizontal :
        held == RADIO_INPUT_UP ? -vertical : vertical;
    return left >= STICK_RELEASE ? held : -1;
}

static void queue_push(radio_input_key_t key, bool pressed)
{
    const unsigned next = (queue_write + 1U) % INPUT_QUEUE_SIZE;
    if(next == queue_read) {
        /* ponytail: bounded input; discard the oldest event instead of allocating. */
        queue_read = (queue_read + 1U) % INPUT_QUEUE_SIZE;
    }
    queue[queue_write] = (radio_input_event_t){key, pressed};
    queue_write = next;
}

static void process_sample(const unsigned char * sample)
{
    uint32_t current;
    memcpy(&current, sample, sizeof(current));
    const bool neutral = sample[76] == 0 ||
        (current & PAD_BUTTON_INTERCEPTED) != 0;
    if(neutral) current = 0;
    const uint64_t at = monotonic_milliseconds();
    /* A direction pressed again at once is the button bouncing under a light thumb: it counts when it stays down. */
    for(unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
        const uint32_t bit = buttons[i].button;
        if(!is_direction(buttons[i].key)) continue;
        if((button_state & bit) != 0 && (current & bit) == 0) direction_released_at[buttons[i].key] = at;
        if((button_state & bit) == 0 && at < direction_released_at[buttons[i].key] + BOUNCE_MS) current &= ~bit;
    }

    const uint32_t changed = button_state ^ current;
    for(unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
        if((changed & buttons[i].button) != 0) {
            const bool down = (current & buttons[i].button) != 0;
            queue_push(buttons[i].key, down);
            if(buttons[i].key == RADIO_INPUT_L1 || buttons[i].key == RADIO_INPUT_R1) {
                if(down) {
                    shoulder_key = buttons[i].key;
                    shoulder_repeat_at = monotonic_milliseconds() + STICK_REPEAT_DELAY_MS;
                } else if(shoulder_key == (int)buttons[i].key) {
                    shoulder_key = -1;
                }
            }
            if(is_direction(buttons[i].key)) {
                if(down) {
                    dpad_key = buttons[i].key;
                    dpad_repeat_at = monotonic_milliseconds() + STICK_REPEAT_DELAY_MS;
                } else if(dpad_key == (int)buttons[i].key) {
                    dpad_key = -1;
                }
            }
        }
    }
    button_state = current;

    int current_analog = neutral ? -1 : stick_direction(sample[4], sample[5], analog_key);
    if(analog_key < 0 && at < analog_released_at + BOUNCE_MS) current_analog = -1;
    if(analog_key >= 0 && current_analog < 0) analog_released_at = at;
    if(current_analog != analog_key) {
        if(analog_key >= 0) queue_push((radio_input_key_t)analog_key, false);
        analog_key = current_analog;
        if(analog_key >= 0) {
            queue_push((radio_input_key_t)analog_key, true);
            analog_repeat_at = monotonic_milliseconds() + STICK_REPEAT_DELAY_MS;
        }
    }
}

static void close_player(unsigned player)
{
    if(player > 0 && player_handle[player] >= 0) scePadClose(player_handle[player]);
    player_handle[player] = -1;
    player_user[player] = -1;
    connected_players &= ~(1U << player);
}

/* Players 2-4 follow the signed-in users: one leaves when their user signs out, and a new user
   takes the first free slot. */
static void scan_users(void)
{
    login_user_list_t list = {{-1, -1, -1, -1}};
    if(sceUserServiceGetLoginUserIdList(&list) < 0) return;
    for(unsigned player = 1; player < MAX_PLAYERS; ++player) {
        if(player_handle[player] < 0) continue;
        bool signed_in = false;
        for(unsigned i = 0; i < 4; ++i) signed_in |= list.user_id[i] == player_user[player];
        if(!signed_in) close_player(player);
    }
    for(unsigned i = 0; i < 4; ++i) {
        const int32_t user = list.user_id[i];
        if(user < 0) continue;
        bool known = false;
        for(unsigned player = 0; player < MAX_PLAYERS; ++player)
            known |= player_handle[player] >= 0 && player_user[player] == user;
        if(known) continue;
        for(unsigned player = 1; player < MAX_PLAYERS; ++player) {
            if(player_handle[player] >= 0) continue;
            int32_t handle = scePadOpen(user, 0, 0, NULL);
            /* A handle this process already holds for the user is reused. */
            if(handle < 0) handle = scePadGetHandle(user, 0, 0);
            if(handle >= 0) {
                player_user[player] = user;
                player_handle[player] = handle;
            }
            break;
        }
    }
}

static void poll_players(void)
{
    const uint64_t now = monotonic_milliseconds();
    if(now >= user_scan_at) {
        user_scan_at = now + USER_SCAN_MS;
        scan_users();
    }
    for(unsigned player = 0; player < MAX_PLAYERS; ++player) {
        unsigned char state[PAD_SAMPLE_SIZE];
        if(player_handle[player] < 0) continue;
        memset(state, 0, sizeof(state));
        if(scePadReadState(player_handle[player], state) == 0 && state[76] != 0)
            connected_players |= 1U << player;
        else
            connected_players &= ~(1U << player);
    }
}

/* the test runner's file-driven input (frontend.cpp), in every build */
void radio_input_development_sample(const void * sample)
{
    if(sample) process_sample(sample);
}


bool radio_input_init(void)
{
    const int user_init = sceUserServiceInitialize(NULL);
    owns_user_service = user_init == 0;

    int32_t user_id = -1;
    if(sceUserServiceGetInitialUser(&user_id) < 0 || scePadInit() < 0) {
        radio_input_shutdown();
        return false;
    }
    pad_handle = scePadOpen(user_id, 0, 0, NULL);
    if(pad_handle < 0) {
        radio_input_shutdown();
        return false;
    }
    queue_read = queue_write = 0;
    button_state = 0;
    analog_key = -1;
    analog_repeat_at = 0;
    shoulder_key = -1;
    dpad_key = -1;
    player_user[0] = user_id;
    player_handle[0] = pad_handle;
    connected_players = 0;
    user_scan_at = 0;
    return true;
}

void radio_input_poll(void)
{
    if(pad_handle < 0) return;
    const int count = scePadRead(pad_handle, samples, PAD_SAMPLE_CAPACITY);
    for(int i = 0; i < count; ++i) process_sample(samples[i]);
    poll_players();
    if(analog_key >= 0) {
        const uint64_t now = monotonic_milliseconds();
        if(now >= analog_repeat_at) {
            queue_push((radio_input_key_t)analog_key, true);
            analog_repeat_at = now + STICK_REPEAT_MS;
        }
    }
    if(shoulder_key >= 0) {
        const uint64_t now = monotonic_milliseconds();
        if(now >= shoulder_repeat_at) {
            queue_push((radio_input_key_t)shoulder_key, true);
            shoulder_repeat_at = now + STICK_REPEAT_MS;
        }
    }
    if(dpad_key >= 0) {
        const uint64_t now = monotonic_milliseconds();
        if(now >= dpad_repeat_at) {
            queue_push((radio_input_key_t)dpad_key, true);
            dpad_repeat_at = now + STICK_REPEAT_MS;
        }
    }
}

bool radio_input_next(radio_input_event_t * event)
{
    if(event == NULL || queue_read == queue_write) return false;
    *event = queue[queue_read];
    queue_read = (queue_read + 1U) % INPUT_QUEUE_SIZE;
    return true;
}

bool radio_input_waiting(void)
{
    return queue_read != queue_write;
}

unsigned radio_input_controllers(void)
{
    return connected_players;
}

bool radio_input_menu_pad(int32_t * user_id, int32_t * handle)
{
    if(pad_handle < 0) return false;
    *user_id = player_user[0];
    *handle = pad_handle;
    return true;
}

bool radio_input_pressed(radio_input_key_t key)
{
    if(key < 0 || key >= RADIO_INPUT_COUNT) return false;
    for(unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
        if(buttons[i].key == key) return (button_state & buttons[i].button) != 0;
    }
    return false;
}

void radio_input_shutdown(void)
{
    for(unsigned player = 1; player < MAX_PLAYERS; ++player) close_player(player);
    close_player(0);
    if(pad_handle >= 0) {
        scePadClose(pad_handle);
        pad_handle = -1;
    }
    if(owns_user_service) {
        sceUserServiceTerminate();
        owns_user_service = false;
    }
    queue_read = queue_write = 0;
    button_state = 0;
    analog_key = -1;
    analog_repeat_at = 0;
    shoulder_key = -1;
    dpad_key = -1;
}
