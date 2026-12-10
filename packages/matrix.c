// matrix.c - Lightweight Matrix Digital Rain for EspixOS (ecc)
int drop[40];

int main() {
    int i;
    int ch;
    for (i = 0; i < 40; i += 1) {
        drop[i] = (rand() % 20) + 1;
    }
    cls();
    color(2);
    while (1) {
        ch = getc();
        if (ch == 'q' || ch == 'Q') break;
        for (i = 0; i < 40; i += 1) {
            xy(i * 2 + 1, drop[i]);
            putc(33 + (rand() % 90));
            int tail = drop[i] - 5;
            if (tail < 1) tail += 22;
            xy(i * 2 + 1, tail);
            putc(' ');
            drop[i] += 1;
            if (drop[i] > 22) drop[i] = 1;
        }
        sleep(55);
    }
    color(0);
    cls();
    return 0;
}
