// How far two streams of raw pictures or samples are apart: diff A B u8|s16 [EVERY]
// Prints the bytes of each, the PSNR in dB (inf: the same) and the largest difference. With EVERY = 4, each fourth byte
// is told apart, by its largest difference (last number): the alpha of RGBA, which is nearly always the same and would
// make every picture look closer than it is.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BLOCK = 1 << 20 };

int main(int argc, char **argv) {
    if (argc < 4) {
        return 2;
    }
    FILE *a = fopen(argv[1], "rb"), *b = fopen(argv[2], "rb");
    uint8_t *x = malloc(BLOCK), *y = malloc(BLOCK);
    if (a == NULL || b == NULL || x == NULL || y == NULL) {
        return 2;
    }
    int wide = strcmp(argv[3], "s16") == 0;
    size_t every = argc > 4 ? (size_t)atoi(argv[4]) : 0;
    unsigned long long in_a = 0, in_b = 0, seen = 0, sum = 0;
    int most = 0, apart = 0;
    for (;;) {
        size_t n = fread(x, 1, BLOCK, a), m = fread(y, 1, BLOCK, b);
        in_a += n;
        in_b += m;
        size_t both = n < m ? n : m;
        if (n == 0 && m == 0) {
            break;
        }
        if (memcmp(x, y, both) == 0) {
            seen += wide ? both / 2 : every == 0 ? both : both - both / every;
            continue;
        }
        for (size_t i = 0; i < (wide ? both / 2 : both); i++) {
            int d;
            if (wide) {
                int16_t p, q;
                memcpy(&p, x + 2 * i, 2);
                memcpy(&q, y + 2 * i, 2);
                d = p - q;
            } else {
                d = x[i] - y[i];
            }
            d = d < 0 ? -d : d;
            if (every != 0 && i % every == every - 1) {
                apart = d > apart ? d : apart;
                continue;
            }
            most = d > most ? d : most;
            sum += (unsigned long long)d * (unsigned long long)d;
            seen++;
        }
    }
    double top = wide ? 32767 : 255;
    printf("%llu %llu %.2f %d %d\n", in_a, in_b, sum == 0 ? INFINITY : 10 * log10(top * top * (double)seen / (double)sum), most, apart);
    return ferror(a) || ferror(b) ? 1 : 0;
}
