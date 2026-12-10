// blink.c - Onboard LED blinker for EspixOS (ecc)
int main() {
    int i;
    prints("Blinking onboard LED (GPIO2) 6 times...\r\n");
    for (i = 0; i < 6; i += 1) {
        led(1);
        prints("ON  ");
        sleep(250);
        led(0);
        prints("OFF\r\n");
        sleep(250);
    }
    return 0;
}
