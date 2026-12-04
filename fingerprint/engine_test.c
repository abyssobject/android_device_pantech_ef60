/*
 * fpc1080_engine_test: bring-up check of the stock matcher under Android 16
 * (not part of the product). It loads libfpc1080_jni.so the same way the HAL
 * does and feeds it synthetic swipes (sine ridge patterns, no biometric data)
 * in a scratch directory, to check that the engine runs, where it writes and
 * that a different pattern is rejected.
 *   fpc1080_engine_test <scratch dir>
 *   fpc1080_engine_test strings <first> <last>   (matcher's built-in string table)
 */
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int CS_Enrol(unsigned char* frames, int count, int finger, int trial, const char* path);
int CS_Verify(unsigned char* frames, int count, const char* path);
void CS_SetSecurityLevel(int level);
int CS_GetSecurityLevel(void);
int CS_GetDefaultSecurityLevel(void);
int CS_GetMaxSecurityLevel(void);
int CS_GetEnrolledFingerList(const char* path, int* list, int size);
int CS_DeleteTemplate(int finger, const char* path);

#define W 128
#define H 8
#define FRAMES 160

/* A whorl-like ridge field; seed changes the centre, period and rotation. */
static void swipe(unsigned char* out, int seed, double jitter) {
    double cx = 64 + 20 * sin(seed * 1.7), cy = 180 + 40 * cos(seed * 2.3);
    double period = 8.0 + (seed % 3), rot = seed * 0.6;
    for (int f = 0; f < FRAMES; f++) {
        for (int r = 0; r < H; r++) {
            double y = f * 2 + r + jitter;
            for (int x = 0; x < W; x++) {
                double dx = x - cx, dy = y - cy;
                double rr = sqrt(dx * dx + dy * dy);
                double a = atan2(dy, dx);
                double v = sin(2 * M_PI * rr / period + 1.5 * sin(a * 2 + rot));
                out[(f * H + r) * W + x] = (unsigned char)(128 + 90 * v);
            }
        }
    }
}

static void list_dir(const char* d) {
    DIR* dir = opendir(d);
    struct dirent* e;
    if (!dir)
        return;
    while ((e = readdir(dir)) != NULL) {
        struct stat st;
        char p[512];
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof(p), "%s/%s", d, e->d_name);
        if (stat(p, &st) == 0)
            printf("  file %s %lld bytes mode %o\n", e->d_name, (long long)st.st_size,
                   st.st_mode & 0777);
    }
    closedir(dir);
}

/*
 * Resource::getString(int) of the matcher: decrypts entry <index> of its built-in string table
 * into a (COW libstdc++) std::string returned through the hidden first argument, whose only
 * member is the pointer to the characters.
 */
void _ZN8Resource9getStringEi(char** out, int index);

/* "strings <first> <last>": print the matcher's string table entries (each in its own process). */
static int print_strings(int first, int last) {
    for (int i = first; i <= last; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            char* s = NULL;
            _ZN8Resource9getStringEi(&s, i);
            printf("string %d: \"%s\"\n", i, s ? s : "(null)");
            fflush(stdout);
            _exit(0);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st))
            printf("string %d: (crashed)\n", i);
    }
    return 0;
}

int main(int argc, char** argv) {
    char tpl[512];
    int list[8], n, ret;
    if (argc == 4 && strcmp(argv[1], "strings") == 0)
        return print_strings(atoi(argv[2]), atoi(argv[3]));
    unsigned char* a = malloc(FRAMES * W * H);
    unsigned char* b = malloc(FRAMES * W * H);
    if (argc < 2 || !a || !b)
        return 2;
    mkdir(argv[1], 0700);
    snprintf(tpl, sizeof(tpl), "%s/csfp.tpl", argv[1]);

    printf("security level: current %d default %d max %d\n", CS_GetSecurityLevel(),
           CS_GetDefaultSecurityLevel(), CS_GetMaxSecurityLevel());
    CS_SetSecurityLevel(CS_GetDefaultSecurityLevel());
    n = CS_GetEnrolledFingerList(tpl, list, 8);
    printf("empty list: %d\n", n);

    for (int t = 0; t < 3; t++) {
        swipe(a, 1, t * 0.7);
        ret = CS_Enrol(a, FRAMES, 1, t, tpl);
        printf("enrol finger 1 trial %d: %d\n", t, ret);
    }
    list_dir(argv[1]);
    n = CS_GetEnrolledFingerList(tpl, list, 8);
    printf("list: %d [%d %d]\n", n, n > 0 ? list[0] : -1, n > 1 ? list[1] : -1);

    swipe(a, 1, 0.3);
    printf("verify same pattern: %d\n", CS_Verify(a, FRAMES, tpl));
    swipe(b, 5, 0.3);
    printf("verify other pattern: %d\n", CS_Verify(b, FRAMES, tpl));
    swipe(b, 9, 0.0);
    printf("verify third pattern: %d\n", CS_Verify(b, FRAMES, tpl));
    printf("verify 3 frames: %d\n", CS_Verify(a, 3, tpl));

    printf("delete finger 1: %d\n", CS_DeleteTemplate(1, tpl));
    n = CS_GetEnrolledFingerList(tpl, list, 8);
    printf("list after delete: %d\n", n);
    list_dir(argv[1]);
    return 0;
}
