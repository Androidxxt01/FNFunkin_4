#pragma once

#ifdef __cplusplus
extern "C" {
#endif

bool ps4_init(void);
void ps4_shutdown(void);

void ps4_clear(int r, int g, int b);
void ps4_draw_rect(int x, int y, int w, int h, int r, int g, int b);
void ps4_present(int frame_id);

void ps4_pad_update(void);
bool ps4_pad_cross_pressed(void);
bool ps4_pad_options_pressed(void);

void ps4_sleep_ms(int ms);

#ifdef __cplusplus
}
#endif
