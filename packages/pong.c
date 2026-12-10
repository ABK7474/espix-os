// pong.c - Retro ANSI Pong vs CPU for EspixOS (ecc)
#include <stdio.h>
#include <stdlib.h>

#define PW 44
#define PH 16

int draw_pad(int x, int y, int ch) {
    xy(x, y - 1); putc(ch);
    xy(x, y);     putc(ch);
    xy(x, y + 1); putc(ch);
    return 0;
}

int main() {
    int py = 8, cy = 8, bx = 22, by = 8, vx = 1, vy = 1;
    int pscore = 0, cscore = 0;
    cls();
    while (1) {
        int k = getc();
        if (k == 'q' || k == 'Q') break;
        draw_pad(3, py, ' ');
        draw_pad(PW - 2, cy, ' ');
        xy(bx, by); putc(' ');

        if ((k == 'w' || k == 'W') && py > 3) py--;
        if ((k == 's' || k == 'S') && py < PH) py++;

        if (by < cy && cy > 3) cy--;
        if (by > cy && cy < PH) cy++;

        bx += vx; by += vy;
        if (by <= 2 || by >= PH + 1) vy = -vy;
        if (bx == 4 && abs(by - py) <= 1) vx = 1;
        if (bx == PW - 3 && abs(by - cy) <= 1) vx = -1;

        if (bx <= 1) { cscore++; bx = 22; by = 8; vx = 1; }
        if (bx >= PW) { pscore++; bx = 22; by = 8; vx = -1; }

        xy(1, 1); color(6);
        printf("EspixOS PONG  YOU %d : %d CPU  (W/S, q quit)   ", pscore, cscore);
        color(2); draw_pad(3, py, '|');
        color(1); draw_pad(PW - 2, cy, '|');
        color(3); xy(bx, by); putc('O');
        sleep(75);
    }
    color(0); cls();
    return 0;
}
