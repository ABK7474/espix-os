// snake.c - Ultra-compact ANSI Snake game for EspixOS (ecc)
#include <stdio.h>
#include <stdlib.h>

#define W 36
#define H 16
int sx[128];
int sy[128];

int draw_border() {
    int i;
    color(6);
    for (i = 1; i <= W + 2; i++) { xy(i, 2); putc('#'); xy(i, H + 3); putc('#'); }
    for (i = 2; i <= H + 3; i++) { xy(1, i); putc('#'); xy(W + 2, i); putc('#'); }
    return 0;
}

int main() {
    int len = 4, dx = 1, dy = 0, score = 0;
    int i;
    for (i = 0; i < len; i++) { sx[i] = 10 - i; sy[i] = 8; }
    int fx = 2 + (rand() % (W - 2));
    int fy = 3 + (rand() % (H - 2));

    cls();
    draw_border();
    while (1) {
        int k = getc();
        if (k == 'q' || k == 'Q') break;
        if ((k == 'w' || k == 'W') && dy == 0) { dx = 0; dy = -1; }
        if ((k == 's' || k == 'S') && dy == 0) { dx = 0; dy =  1; }
        if ((k == 'a' || k == 'A') && dx == 0) { dx = -1; dy = 0; }
        if ((k == 'd' || k == 'D') && dx == 0) { dx =  1; dy = 0; }

        int tx = sx[len - 1], ty = sy[len - 1];
        for (i = len - 1; i > 0; i--) { sx[i] = sx[i - 1]; sy[i] = sy[i - 1]; }
        sx[0] += dx; sy[0] += dy;

        if (sx[0] <= 1 || sx[0] >= W + 2 || sy[0] <= 2 || sy[0] >= H + 3) break;
        int hit = 0;
        for (i = 1; i < len; i++) { if (sx[0] == sx[i] && sy[0] == sy[i]) hit = 1; }
        if (hit) break;

        if (sx[0] == fx && sy[0] == fy) {
            score += 10;
            if (len < 120) { sx[len] = tx; sy[len] = ty; len++; }
            fx = 2 + (rand() % (W - 2));
            fy = 3 + (rand() % (H - 2));
            led(1);
        } else {
            xy(tx, ty); putc(' ');
            led(0);
        }

        xy(1, 1); color(7);
        printf("EspixOS SNAKE  Score:%d  (WASD move, q quit)   ", score);
        xy(fx, fy); color(1); putc('@');
        xy(sx[0], sy[0]); color(2); putc('O');
        sleep(110);
    }
    led(0);
    xy(8, 10); color(1);
    printf("GAME OVER! Final Score: %d", score);
    color(0);
    xy(1, H + 5);
    return 0;
}
