// EglantinePS5 - A light touch of the stick or the D-pad is one move in the menus (eglantineps5/radio_input.c).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
#undef NDEBUG
#include "eglantineps5/radio_input.c"

#include <assert.h>
#include <stdio.h>

int scePadInit(void) { return 0; }
int scePadOpen(int32_t user_id, int32_t type, int32_t index, const void *param) { (void)user_id, (void)type, (void)index, (void)param; return 1; }
int scePadClose(int32_t handle) { (void)handle; return 0; }
int scePadRead(int32_t handle, void *data, int32_t num) { (void)handle, (void)data, (void)num; return 0; }
int scePadReadState(int32_t handle, void *data) { (void)handle, (void)data; return 0; }
int scePadGetHandle(int32_t user_id, int32_t type, int32_t index) { (void)user_id, (void)type, (void)index; return 1; }
int sceUserServiceGetLoginUserIdList(login_user_list_t *list) { (void)list; return -1; }
int sceUserServiceInitialize(void *init) { (void)init; return 0; }
int sceUserServiceGetInitialUser(int32_t *user_id) { *user_id = 1; return 0; }
int sceUserServiceTerminate(void) { return 0; }

static void sleep_ms(long ms)
{
    const struct timespec wait = {0, ms * 1000000L};
    nanosleep(&wait, NULL);
}
static void feed(uint32_t held, int x, int y)
{
    unsigned char sample[PAD_SAMPLE_SIZE] = {0};
    memcpy(sample, &held, sizeof(held));
    sample[4] = (unsigned char)x, sample[5] = (unsigned char)y, sample[76] = 1;
    process_sample(sample);
    sleep_ms(4);
}
static int presses(int key)
{
    int count = 0;
    radio_input_event_t event;
    while(radio_input_next(&event)) count += event.pressed && (key < 0 || (int)event.key == key);
    return count;
}

int main(void)
{
    assert(radio_input_init());
    // A thumb that hovers where a press begins.
    static const int kTremble[] = {128, 170, 198, 203, 197, 202, 190, 201, 196, 205, 188, 201, 150, 128};
    for(unsigned i = 0; i < sizeof(kTremble) / sizeof(kTremble[0]); ++i) feed(0, kTremble[i], 128);
    assert(presses(-1) == 1);
    sleep_ms(80);
    // Let go, it swings past the middle to the other side.
    static const int kSwing[] = {128, 255, 255, 120, 40, 50, 110, 128};
    for(unsigned i = 0; i < sizeof(kSwing) / sizeof(kSwing[0]); ++i) feed(0, 128, kSwing[i]);
    assert(presses(-1) == 1);
    sleep_ms(80);
    // Held between two directions: the first stays. Turned clearly: the other one.
    feed(0, 220, 128), feed(0, 220, 222), feed(0, 218, 224), feed(0, 222, 219);
    assert(presses(-1) == 1);
    feed(0, 140, 250);
    assert(presses(RADIO_INPUT_DOWN) == 1);
    feed(0, 128, 128);
    presses(-1);
    // The D-pad under a light thumb; then two real presses.
    uint32_t right = 0;
    for(unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i)
        if(buttons[i].key == RADIO_INPUT_RIGHT) right = buttons[i].button;
    static const int kBounce[] = {1, 0, 1, 1, 0, 1, 0, 0};
    sleep_ms(80);
    for(unsigned i = 0; i < sizeof(kBounce) / sizeof(kBounce[0]); ++i) feed(kBounce[i] ? right : 0, 128, 128);
    assert(presses(-1) == 1);
    for(int i = 0; i < 2; ++i) {
        sleep_ms(90);
        feed(right, 128, 128), feed(0, 128, 128);
    }
    assert(presses(RADIO_INPUT_RIGHT) == 2);
    puts("menu-stick: ok");
    return 0;
}
