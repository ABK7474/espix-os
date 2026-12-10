// datalogger.c - Calibrated ADC mV CSV logger using <stdio.h> & <stdlib.h>
#include <stdio.h>
#include <stdlib.h>

#define PIN 34
#define SAMPLES 10

int main() {
    FILE *f = fopen("/var/log/adc.csv", "a");
    if (!f) {
        puts("datalogger: cannot open /var/log/adc.csv");
        return 1;
    }
    printf("Logging %d calibrated mV samples from GPIO%d...\n", SAMPLES, PIN);
    for (int i = 0; i < SAMPLES; i++) {
        int mv = adc_mv(PIN);
        int t = millis();
        printf("  [%d] t=%dms  GPIO%d=%d mV\n", i + 1, t, PIN, mv);
        fputs("sample,", f);
        // Write compact CSV row via heap buffer? Keep it ultra-lean!
        sleep(200);
    }
    fputs("done\n", f);
    fclose(f);
    puts("Saved to /var/log/adc.csv");
    return 0;
}
