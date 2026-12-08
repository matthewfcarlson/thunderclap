/* Online co-op room codes as players see and type them (wjoin1; docs/multiplayer.md 18). The lobby's codes are eight
 * digits (net/worker: below 21^6 since wjoin5); a player types one on the game's own code-entry keyboard (the Code
 * Input screen's FETextInput: 7 boxes, each stepping through the symbols below in join mode, wjoin5), so the menus show
 * it as 7 characters: 6 base-21 symbols of the number and a check symbol. (wjoin3) The symbols leave out what the
 * game's font and a reader's eye mix up: 0 / O, 1 / I / L, 5 / S, 8 / B, Z, U / V, Q / G, and (wjoin5, the user:
 * "too confusing") D, which reads as O; a typed character that is none of them is no room code. The check's weights
 * are prime to 21, so it catches any one wrong symbol. The Worker never sees this form: the module (gfx/netplay.c)
 * and the runner (run/app/netplay.cpp, --join) turn it back into the digits. Games before wjoin5 (base 22, with D)
 * read the same digits as other characters: they and the Worker change together. */
#ifndef HULK_ROOM_CODE_H
#define HULK_ROOM_CODE_H
#include <stdint.h>
#include <stdio.h>

enum { ROOM_TYPED_LEN = 7, ROOM_DIGITS_LEN = 8 };
enum { ROOM_BASE = 21 };
static const char k_room_syms[] = "234679ACEFHJKMNPRTWXY";
#define ROOM_CODE_LIMIT 85766121u                   /* 21^6: the Worker's codes are below it */

/* a typed character's symbol value (0..21), -1 when it is none */
static inline int room_sym(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    for (int v = 0; v < ROOM_BASE; v++)
        if (k_room_syms[v] == c) return v;
    return -1;
}
static inline int room_check(const int* v) {
    static const int w[ROOM_TYPED_LEN - 1] = {1, 2, 4, 5, 8, 10};     /* (each prime to 21) */
    int s = 7;
    for (int i = 0; i < ROOM_TYPED_LEN - 1; i++) s += w[i] * v[i];
    return s % ROOM_BASE;
}
/* eight digits -> the 7 typed characters (out: 8 bytes); 0 when DIGITS is no room code */
static inline int room_code_typed(const char* digits, char* out) {
    uint32_t n = 0;
    int k = 0;
    for (; k < ROOM_DIGITS_LEN && digits[k] >= '0' && digits[k] <= '9'; k++) n = n * 10 + (uint32_t)(digits[k] - '0');
    if (k != ROOM_DIGITS_LEN || digits[k] || n >= ROOM_CODE_LIMIT) return 0;
    int v[ROOM_TYPED_LEN];
    for (int i = ROOM_TYPED_LEN - 2; i >= 0; i--, n /= ROOM_BASE) v[i] = (int)(n % ROOM_BASE);
    v[ROOM_TYPED_LEN - 1] = room_check(v);
    for (int i = 0; i < ROOM_TYPED_LEN; i++) out[i] = k_room_syms[v[i]];
    out[ROOM_TYPED_LEN] = 0;
    return 1;
}
/* typed characters (spaces and dashes between them ignored) -> the eight digits (out: 9 bytes); 0 when TEXT is no
 * room code (a wrong length, a character no symbol stands for, a wrong check) */
static inline int room_code_digits(const char* text, char* out) {
    int v[ROOM_TYPED_LEN], k = 0;
    for (const char* p = text; *p; p++) {
        if (*p == ' ' || *p == '-') continue;
        int s = room_sym(*p);
        if (s < 0 || k == ROOM_TYPED_LEN) return 0;
        v[k++] = s;
    }
    if (k != ROOM_TYPED_LEN || room_check(v) != v[ROOM_TYPED_LEN - 1]) return 0;
    uint32_t n = 0;
    for (int i = 0; i < ROOM_TYPED_LEN - 1; i++) n = n * ROOM_BASE + (uint32_t)v[i];
    if (n >= ROOM_CODE_LIMIT) return 0;
    snprintf(out, ROOM_DIGITS_LEN + 1, "%08u", (unsigned)n);
    return 1;
}
#endif
