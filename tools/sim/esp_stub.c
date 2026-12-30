#include <stdint.h>
/* Deterministic virtual clock: first call is t0=0, then 0,20,40,... ms so
 * boot_anim_play() renders one frame every 20 ms exactly. */
int64_t esp_timer_get_time(void)
{
    static int first = 1;
    static int64_t step = 0;
    if (first) { first = 0; return 0; }     /* t0 */
    int64_t t = step;
    step += 20000;                          /* FRAME_MS (20) * 1000 us */
    return t;
}
