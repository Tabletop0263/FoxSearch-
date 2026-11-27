#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "bookmarks.h"

BmEntry bm_list[BM_MAX];     int bm_count   = 0;
BmEntry hist_list[HIST_MAX]; int hist_count = 0;

static void ensure_dir(void) {
    mkdir("/3ds", 0777);
    mkdir("/3ds/FoxSearch", 0777);
}

/* Replace characters that would break the one-entry-per-line TSV format. */
static void clean_field(char* s) {
    for (; *s; s++)
        if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' ';
}

/* Parse "url<TAB>title" lines from `path` into list[] (max entries). */
static int load_list(const char* path, BmEntry* list, int max) {
    int n = 0;
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    char line[BM_URL_LEN + BM_TITLE_LEN + 4];
    while (n < max && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!line[0]) continue;
        char* tab = strchr(line, '\t');
        if (tab) *tab = '\0';
        snprintf(list[n].url,   BM_URL_LEN,   "%s", line);
        snprintf(list[n].title, BM_TITLE_LEN, "%s", tab ? tab + 1 : line);
        n++;
    }
    fclose(f);
    return n;
}

void bm_load(void) {
    ensure_dir();
    bm_count = load_list(BM_FILE, bm_list, BM_MAX);
}

void bm_save(void) {
    ensure_dir();
    FILE* f = fopen(BM_FILE, "w");
    if (!f) return;
    for (int i = 0; i < bm_count; i++) {
        clean_field(bm_list[i].url);
        clean_field(bm_list[i].title);
        fprintf(f, "%s\t%s\n", bm_list[i].url, bm_list[i].title);
    }
    fclose(f);
}

bool bm_add(const char* url, const char* title) {
    if (bm_count >= BM_MAX || bm_exists(url)) return false;
    snprintf(bm_list[bm_count].url,   BM_URL_LEN,   "%s", url);
    snprintf(bm_list[bm_count].title, BM_TITLE_LEN, "%s", (title && title[0]) ? title : url);
    bm_count++;
    bm_save();
    return true;
}

bool bm_remove(int idx) {
    if (idx < 0 || idx >= bm_count) return false;
    memmove(&bm_list[idx], &bm_list[idx+1],
            (size_t)(bm_count - idx - 1) * sizeof(BmEntry));
    bm_count--;
    bm_save();
    return true;
}

bool bm_exists(const char* url) {
    for (int i = 0; i < bm_count; i++)
        if (strcmp(bm_list[i].url, url) == 0) return true;
    return false;
}

void hist_load(void) {
    ensure_dir();
    hist_count = load_list(HIST_FILE, hist_list, HIST_MAX);
}

void hist_save(void) {
    ensure_dir();
    FILE* f = fopen(HIST_FILE, "w");
    if (!f) return;
    for (int i = 0; i < hist_count; i++) {
        clean_field(hist_list[i].url);
        clean_field(hist_list[i].title);
        fprintf(f, "%s\t%s\n", hist_list[i].url, hist_list[i].title);
    }
    fclose(f);
}

void hist_push(const char* url, const char* title) {
    /* Remove duplicate if exists */
    for (int i = 0; i < hist_count; i++) {
        if (strcmp(hist_list[i].url, url) == 0) {
            memmove(&hist_list[i], &hist_list[i+1],
                    (size_t)(hist_count - i - 1) * sizeof(BmEntry));
            hist_count--;
            break;
        }
    }
    /* Shift and prepend */
    if (hist_count >= HIST_MAX) hist_count = HIST_MAX - 1;
    memmove(&hist_list[1], &hist_list[0],
            (size_t)hist_count * sizeof(BmEntry));
    snprintf(hist_list[0].url,   BM_URL_LEN,   "%s", url);
    snprintf(hist_list[0].title, BM_TITLE_LEN, "%s", (title && title[0]) ? title : url);
    hist_count++;
    hist_save();
}
