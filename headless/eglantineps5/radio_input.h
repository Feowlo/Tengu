#ifndef RADIO_INPUT_H
#define RADIO_INPUT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RADIO_INPUT_CROSS,
    RADIO_INPUT_CIRCLE,
    RADIO_INPUT_SQUARE,
    RADIO_INPUT_TRIANGLE,
    RADIO_INPUT_OPTIONS,
    RADIO_INPUT_L1,
    RADIO_INPUT_R1,
    RADIO_INPUT_UP,
    RADIO_INPUT_DOWN,
    RADIO_INPUT_LEFT,
    RADIO_INPUT_RIGHT,
    RADIO_INPUT_L2,
    RADIO_INPUT_R2,
    RADIO_INPUT_TOUCHPAD,
    RADIO_INPUT_COUNT
} radio_input_key_t;

typedef struct {
    radio_input_key_t key;
    bool pressed;
} radio_input_event_t;

bool radio_input_init(void);
void radio_input_poll(void);
/* the test runner's file-driven input (frontend.cpp), in every build */
void radio_input_development_sample(const void * sample);

bool radio_input_next(radio_input_event_t * event);
/* Whether radio_input_next has one. */
bool radio_input_waiting(void);
bool radio_input_pressed(radio_input_key_t key);
/* The players whose controller is connected (bit 0: the one driving the menu; bits 1-3: the
   other signed-in users), as of the last poll. */
unsigned radio_input_controllers(void);
/* The user and the open handle of the controller driving the menu (false: none). The handle stays
   this file's: who uses it stops before radio_input_shutdown. */
bool radio_input_menu_pad(int32_t * user_id, int32_t * handle);
void radio_input_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif
