// cube3d.c - 1980s Fixed-Point 3D Wireframe Cube for EspixOS (ecc)
// Uses a 1-bit 48x20 framebuffer packed into 30 ints (120 bytes!) & integer trig.

int fb[32];
int vx[8];
int vy[8];
int vz[8];
int px[8];
int py[8];
int ea[12];
int eb[12];

int clear_fb() {
    int i;
    for (i = 0; i < 30; i += 1) {
        fb[i] = 0;
    }
    return 0;
}

int plot(int x, int y) {
    if (x < 0 || x >= 48 || y < 0 || y >= 20) return 0;
    int idx = y * 48 + x;
    fb[idx >> 5] = fb[idx >> 5] | (1 << (idx & 31));
    return 0;
}

int line(int x0, int y0, int x1, int y1) {
    int dx = abs(x1 - x0);
    int dy = -abs(y1 - y0);
    int sx = -1;
    if (x0 < x1) sx = 1;
    int sy = -1;
    if (y0 < y1) sy = 1;
    int err = dx + dy;
    int e2;
    while (1) {
        plot(x0, y0);
        if (x0 == x1 && y0 == y1) break;
        e2 = err * 2;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
    return 0;
}

int init_cube() {
    vx[0] = -100; vy[0] = -100; vz[0] = -100;
    vx[1] =  100; vy[1] = -100; vz[1] = -100;
    vx[2] =  100; vy[2] =  100; vz[2] = -100;
    vx[3] = -100; vy[3] =  100; vz[3] = -100;
    vx[4] = -100; vy[4] = -100; vz[4] =  100;
    vx[5] =  100; vy[5] = -100; vz[5] =  100;
    vx[6] =  100; vy[6] =  100; vz[6] =  100;
    vx[7] = -100; vy[7] =  100; vz[7] =  100;

    ea[0]=0; eb[0]=1; ea[1]=1; eb[1]=2; ea[2]=2; eb[2]=3; ea[3]=3; eb[3]=0;
    ea[4]=4; eb[4]=5; ea[5]=5; eb[5]=6; ea[6]=6; eb[6]=7; ea[7]=7; eb[7]=4;
    ea[8]=0; eb[8]=4; ea[9]=1; eb[9]=5; ea[10]=2; eb[10]=6; ea[11]=3; eb[11]=7;
    return 0;
}

int render(int ang) {
    int r;
    int c;
    int idx;
    xy(1, 1);
    color(6);
    prints("EspixOS 3D Cube [fixed-point, 120B FB]  angle=");
    print(ang);
    prints("  (q/Ctrl+C quit)   ");
    color(2);
    for (r = 0; r < 20; r += 1) {
        xy(1, r + 2);
        for (c = 0; c < 48; c += 1) {
            idx = r * 48 + c;
            if ((fb[idx >> 5] >> (idx & 31)) & 1) {
                putc('#');
            } else {
                putc(' ');
            }
        }
    }
    return 0;
}

int main() {
    init_cube();
    cls();
    int a = 0;
    int b = 0;
    int i;
    int sa; int ca; int sb; int cb;
    int x1; int y1; int z1; int y2; int z2;
    int k;
    while (1) {
        k = getc();
        if (k == 'q' || k == 'Q') break;

        clear_fb();
        sa = sin256(a); ca = cos256(a);
        sb = sin256(b); cb = cos256(b);

        for (i = 0; i < 8; i += 1) {
            // Rotate around Y
            x1 = (vx[i] * ca - vz[i] * sa) >> 8;
            z1 = (vx[i] * sa + vz[i] * ca) >> 8;
            y1 = vy[i];
            // Rotate around X
            y2 = (y1 * cb - z1 * sb) >> 8;
            z2 = (y1 * sb + z1 * cb) >> 8;
            // Perspective projection (z2 + 340)
            px[i] = 24 + (x1 * 48) / (z2 + 340);
            py[i] = 10 + (y2 * 24) / (z2 + 340);
        }

        for (i = 0; i < 12; i += 1) {
            line(px[ea[i]], py[ea[i]], px[eb[i]], py[eb[i]]);
        }

        render(a);
        a = (a + 6) % 360;
        b = (b + 4) % 360;
        sleep(45);
    }
    color(0);
    cls();
    return 0;
}
