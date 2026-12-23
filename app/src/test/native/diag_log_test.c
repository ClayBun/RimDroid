/*
 * Host-side test for the unified native diagnostic logger:
 * redaction, normal/verbose filtering, async output, rotation and crash records.
 *
 * Build/run (from repository root):
 *   cc -std=c11 -Wall -Wextra -Werror -DRD_DIAG_MAX_BYTES=700 -Iapp/src/main/cpp \
 *      app/src/main/cpp/diag_log.c app/src/test/native/diag_log_test.c -pthread -o /tmp/diag_log_test
 *   /tmp/diag_log_test
 */
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "diag_log.h"

static char *read_all(const char *path, long *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1);
    assert(buf != NULL);
    if (n > 0) assert(fread(buf, 1, (size_t)n, f) == (size_t)n);
    buf[n] = '\0';
    fclose(f);
    if (out_len) *out_len = n;
    return buf;
}

int main(void) {
    char dir[] = "/tmp/rd_diag_testXXXXXX";
    assert(mkdtemp(dir) != NULL);
    char log[512], crash[512];
    snprintf(log, sizeof(log), "%s/rimdroid_diag.log", dir);
    snprintf(crash, sizeof(crash), "%s/native_crash.log", dir);
    setenv("RIMDROID_DIAG_LOG", log, 1);
    setenv("RIMDROID_DIAG_CRASH_LOG", crash, 1);
    setenv("RIMDROID_DIAG_SESSION", "TEST-SID", 1);
    setenv("RIMDROID_DIAG_VERBOSE", "0", 1);
    rd_diag_reload_config();

    rd_diag_log('I', "TEST", "hello password=secret123 token: abcdef Authorization: Bearer eyJabcdefghij user foo@example.com");
    rd_diag_log('W', "TEST", "warn no=%d", 42);
    rd_diag_log('D', "TEST", "debug hidden");
    usleep(200000);

    long n = 0;
    char *s = read_all(log, &n);
    assert(s != NULL && n > 0);
    assert(strstr(s, " | I | sid=TEST-SID | TEST | pid=") != NULL);
    assert(strstr(s, "secret123") == NULL);
    assert(strstr(s, "abcdef") == NULL);
    assert(strstr(s, "eyJabcdefghij") == NULL);
    assert(strstr(s, "foo@example.com") == NULL);
    assert(strstr(s, "debug hidden") == NULL);
    assert(strstr(s, "warn no=42") != NULL);
    free(s);

    setenv("RIMDROID_DIAG_VERBOSE", "1", 1);
    rd_diag_reload_config();
    assert(rd_diag_is_verbose() == 1);
    rd_diag_log('D', "TEST", "debug visible");
    rd_diag_record_crash("TEST", 11, 1, 0x1234, 0x5678, 0x9abc, 0xdef0);
    usleep(200000);

    s = read_all(log, &n);
    assert(s != NULL);
    assert(strstr(s, "debug visible") != NULL);
    assert(strstr(s, " | F | sid=TEST-SID | TEST |") != NULL);
    assert(strstr(s, "NATIVE_CRASH sig=SIGSEGV(11)") != NULL);
    free(s);

    s = read_all(crash, &n);
    assert(s != NULL);
    assert(strstr(s, " | F | sid=TEST-SID | TEST |") != NULL);
    free(s);

    for (int i = 0; i < 40; i++)
        rd_diag_log('I', "ROT", "line-%02d-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", i);
    usleep(300000);
    int files = 0;
    DIR *d = opendir(dir);
    assert(d != NULL);
    for (struct dirent *e = readdir(d); e != NULL; e = readdir(d)) {
        if (strncmp(e->d_name, "rimdroid_diag", 13) == 0) files++;
    }
    closedir(d);
    struct stat st;
    assert(stat(log, &st) == 0);
    assert(files <= 5 && files >= 2);
    assert(st.st_size <= (off_t)RD_DIAG_MAX_BYTES);
    printf("diag_log tests passed (%d rotated files, active %ld bytes)\n", files, (long)st.st_size);
    return 0;
}
