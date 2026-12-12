/*
 * Myna v0.3 — 작고 빠른 바이트코드 인터프리터 언어 (C 구현)
 *
 * 빌드:  cc -O2 -o myna myna.c -lm
 * 실행:  ./myna 파일.myn
 *        ./myna -d 파일.myn            컴파일된 바이트코드 보기
 *        ./myna --gc-stress 파일.myn   객체를 만들 때마다 GC 실행 (GC 검증용)
 *
 * 전체 흐름:
 *   소스 코드 → [렉서] → 토큰 → [컴파일러(Pratt 파서)] → 바이트코드 → [VM]
 *
 * v0.2에서 추가된 것:
 *   - 리스트 [1, 2, 3], 맵 {이름: "값"}, 인덱스 a[i], 필드 m.이름
 *   - for x in 리스트/맵/문자열, break, continue
 *   - 복합 대입 += -= *= /=, 포함 검사 x in y
 *   - 마크-스윕 가비지 컬렉터 (문자열, 리스트, 맵)
 *   - 내장 함수: len push pop remove keys values str num type join split input
 *   - 합친 명령어: n - 1 → SUB_K, if n < 2 → JLT_K, x = ... → SET_*_POP
 *   - claude(프롬프트, 유형, 옵션): Claude Code를 불러 결과를 Myna 값으로 받기
 *   - to_json / from_json
 *
 * v0.3에서 추가된 것:
 *   - 선택적 유형 표기: let 나이: int = 29,  fn f(a: [string]) -> {이름: string} { }
 *     유형: int number string bool any list map fn, [T], {키: T}, "a"|"b", T?
 *     유형을 적은 변수·매개변수·반환값은 실행 중에 검사한다 (적지 않으면 예전과 같음)
 *   - fn 요약(글: string) -> {제목: string} by claude
 *     함수 본문 대신 Claude Code가 시그니처를 보고 결과를 만들어 준다
 *   - by 뒤에는 에이전트 이름이 온다: by claude, by codex
 *     codex(프롬프트, 유형, 옵션)으로 Codex CLI도 같은 방식으로 부를 수 있다
 *   - by 블록(식): let 불만 = by claude(리뷰들) -> [string] { 공통 불만을 정리해줘 }
 *     { } 안은 에이전트에게 보낼 글이고, 괄호 안에 적은 변수의 값이 함께 넘어간다
 *
 * 속도를 위한 설계:
 *   - 지역/전역 변수는 컴파일 시점에 번호로 바뀐다 (실행 중 이름 조회 없음).
 *   - GCC/Clang에서는 computed goto로 명령어를 분기한다.
 *   - 컴파일러가 자주 나오는 명령어 조합을 하나로 합친다.
 */
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

/* ============================================================
 * 0. 값과 객체
 * ============================================================ */
typedef enum { V_NIL, V_BOOL, V_NUM, V_STR, V_LIST, V_MAP, V_FN, V_NATIVE, V_UNDEF } VType;
typedef enum { O_STR, O_LIST, O_MAP } OType;

/* GC가 관리하는 객체의 공통 머리. 모든 객체는 objects 연결 리스트에 매달린다. */
typedef struct Obj { struct Obj *next; uint8_t type; bool marked; } Obj;

typedef struct Str Str;
typedef struct List List;
typedef struct Map Map;
typedef struct Fn Fn;
typedef struct Value Value;
/* 내장 함수: 성공하면 *out에 결과를 넣고 true, 실패하면 nerr()로 메시지를 남기고 false */
typedef bool (*NativeFn)(int argc, Value *args, Value *out);

struct Value {
    VType t;
    union { bool b; double n; Obj *o; Str *s; List *l; Map *m; Fn *f; NativeFn nat; } as;
};

struct Str  { Obj obj; int len; uint32_t hash; char chars[]; };
struct List { Obj obj; int count, cap; Value *items; };
typedef struct { Value key, val; } Entry;
/* 맵: 넣은 순서를 지키는 해시 테이블.
 * entries는 넣은 순서대로 쌓이고, index는 해시 → entries 번호를 가리킨다.
 * 지운 칸은 key를 V_UNDEF로 표시했다가 표를 다시 만들 때 정리한다. */
struct Map  { Obj obj; int count, cap, live, icap; Entry *entries; int32_t *index; };

#define NIL_V       ((Value){V_NIL,    {.n = 0}})
#define UNDEF_V     ((Value){V_UNDEF,  {.n = 0}})
#define BOOL_V(x)   ((Value){V_BOOL,   {.b = (x)}})
#define NUM_V(x)    ((Value){V_NUM,    {.n = (x)}})
#define STR_V(x)    ((Value){V_STR,    {.s = (x)}})
#define LIST_V(x)   ((Value){V_LIST,   {.l = (x)}})
#define MAP_V(x)    ((Value){V_MAP,    {.m = (x)}})
#define FN_V(x)     ((Value){V_FN,     {.f = (x)}})
#define NATIVE_V(x) ((Value){V_NATIVE, {.nat = (x)}})
#define IS_OBJ(v)   ((v).t == V_STR || (v).t == V_LIST || (v).t == V_MAP)

static void *xrealloc(void *p, size_t n) {
    p = realloc(p, n);
    if (!p && n) { fprintf(stderr, "메모리가 부족합니다\n"); exit(70); }
    return p;
}

static char *xstrndup(const char *s, int n) {
    char *p = xrealloc(NULL, n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

/* 바이트코드 묶음과 함수. 함수는 컴파일할 때만 만들어지고 끝까지 살아 있다 (GC 대상 아님). */
typedef struct {
    uint8_t *code; int *lines; int count, cap;
    Value *consts; int nconsts, cconsts;
} Chunk;

struct Fn { int arity; Chunk chunk; char *name; };

static Fn **all_fns;        /* GC가 모든 함수의 상수를 루트로 삼기 위한 목록 */
static int nfns, cfns;

/* 전역 변수: 이름은 컴파일할 때 번호로 바뀌고, 실행 중에는 gvals 배열만 쓴다 */
static char **gnames;
static Value *gvals;
static Value *gtypes;       /* 전역 변수의 유형 (컴파일 시점에만 사용, 없으면 V_UNDEF) */
static int nglobals, cglobals;

/* VM 스택 (GC 루트이므로 여기서 선언) */
#define FRAMES_MAX 1024
#define FRAME_ROOM 512                 /* 한 호출이 쓸 수 있는 칸 수의 여유분 */
#define STACK_MAX ((FRAMES_MAX + 2) * FRAME_ROOM)
static Value stack[STACK_MAX];
static Value *vm_sp = stack;           /* GC가 볼 스택 꼭대기 (할당 전에 맞춰 둔다) */

/* ============================================================
 * 1. 메모리와 가비지 컬렉터 (마크-스윕)
 * ============================================================ */
static Obj *objects;
static size_t bytes_alloc, next_gc = 1u << 20;
static bool gc_on, gc_stress;
static Obj **gray;
static int ngray, cgray;
static Value *tmp_roots;               /* 내장 함수가 만드는 중인 객체를 잠시 보호 */
static int ntmp, ctmp;
static void collect(void);

/* 모든 힙 메모리는 이 함수를 거쳐 크기를 센다. GC는 여기서 일어나지 않는다. */
static void *mem(void *p, size_t old, size_t sz) {
    bytes_alloc = bytes_alloc - old + sz;
    if (sz == 0) { free(p); return NULL; }
    return xrealloc(p, sz);
}

/* 객체를 새로 만들 때만 GC가 일어날 수 있다.
 * 그러므로 이 함수를 부르기 전에 살아 있어야 할 값은 모두 루트(스택, 전역, tmp_roots)에 있어야 한다. */
static Obj *alloc_obj(size_t size, OType t) {
    if (gc_on && (gc_stress || bytes_alloc > next_gc)) collect();
    Obj *o = mem(NULL, 0, size);
    o->type = t;
    o->marked = false;
    o->next = objects;
    objects = o;
    return o;
}

static void tmp_push(Value v) {
    if (ntmp == ctmp) {
        ctmp = ctmp < 16 ? 16 : ctmp * 2;
        tmp_roots = xrealloc(tmp_roots, ctmp * sizeof(Value));
    }
    tmp_roots[ntmp++] = v;
}
static void tmp_pop(void) { ntmp--; }

static uint32_t hash_bytes(const char *s, int n) {
    uint32_t h = 2166136261u;                      /* FNV-1a */
    for (int i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
    return h;
}

static Str *str_alloc(int len) {
    Str *s = (Str *)alloc_obj(sizeof(Str) + len + 1, O_STR);
    s->len = len;
    s->hash = 0;
    s->chars[len] = '\0';
    return s;
}
static Str *str_seal(Str *s) { s->hash = hash_bytes(s->chars, s->len); return s; }
static Str *str_new(const char *p, int len) {
    Str *s = str_alloc(len);
    memcpy(s->chars, p, len);
    return str_seal(s);
}

static List *list_new(void) {
    List *l = (List *)alloc_obj(sizeof(List), O_LIST);
    l->count = l->cap = 0;
    l->items = NULL;
    return l;
}
static void list_reserve(List *l, int need) {
    if (need <= l->cap) return;
    int nc = l->cap < 8 ? 8 : l->cap * 2;
    while (nc < need) nc *= 2;
    l->items = mem(l->items, sizeof(Value) * l->cap, sizeof(Value) * nc);
    l->cap = nc;
}
static void list_push(List *l, Value v) {
    list_reserve(l, l->count + 1);
    l->items[l->count++] = v;
}

static bool values_equal(Value a, Value b) {
    if (a.t != b.t) return false;
    switch (a.t) {
    case V_NIL:    return true;
    case V_BOOL:   return a.as.b == b.as.b;
    case V_NUM:    return a.as.n == b.as.n;
    case V_STR:    return a.as.s == b.as.s ||
                          (a.as.s->len == b.as.s->len && a.as.s->hash == b.as.s->hash &&
                           memcmp(a.as.s->chars, b.as.s->chars, a.as.s->len) == 0);
    case V_LIST:   return a.as.l == b.as.l;       /* 리스트와 맵은 같은 객체일 때만 같다 */
    case V_MAP:    return a.as.m == b.as.m;
    case V_FN:     return a.as.f == b.as.f;
    case V_NATIVE: return a.as.nat == b.as.nat;
    default:       return false;
    }
}

/* 맵 키로 쓸 수 있는 값: 문자열, 숫자, 불리언 */
static bool valid_key(Value k) { return k.t == V_STR || k.t == V_NUM || k.t == V_BOOL; }

static uint32_t hash_value(Value k) {
    switch (k.t) {
    case V_STR:  return k.as.s->hash;
    case V_BOOL: return k.as.b ? 1231u : 1237u;
    case V_NUM: {
        double d = k.as.n;
        if (d == 0) d = 0;                         /* -0과 0을 같게 */
        uint64_t u;
        memcpy(&u, &d, sizeof u);
        u ^= u >> 33; u *= 0xff51afd7ed558ccdULL; u ^= u >> 33;
        return (uint32_t)u;
    }
    default: return 0;
    }
}

static Map *map_new(void) {
    Map *m = (Map *)alloc_obj(sizeof(Map), O_MAP);
    m->count = m->cap = m->live = m->icap = 0;
    m->entries = NULL;
    m->index = NULL;
    return m;
}

/* 키가 있는 index 칸 번호, 없으면 -1 */
static int map_find(Map *m, Value k, uint32_t h) {
    if (m->icap == 0) return -1;
    uint32_t mask = (uint32_t)m->icap - 1;
    for (uint32_t i = h & mask;; i = (i + 1) & mask) {
        int32_t e = m->index[i];
        if (e == -1) return -1;
        if (values_equal(m->entries[e].key, k)) return (int)i;
    }
}

static void map_place(Map *m, int e) {
    uint32_t mask = (uint32_t)m->icap - 1;
    uint32_t i = hash_value(m->entries[e].key) & mask;
    while (m->index[i] != -1) i = (i + 1) & mask;
    m->index[i] = e;
}

/* 지운 칸을 정리하고 index를 넉넉한 크기로 다시 만든다 */
static void map_rebuild(Map *m) {
    int j = 0;
    for (int i = 0; i < m->count; i++)
        if (m->entries[i].key.t != V_UNDEF) m->entries[j++] = m->entries[i];
    m->count = j;
    int need = 8;
    while (need < (m->count + 1) * 4) need *= 2;   /* 채움 비율 1/4 이하로 시작 */
    m->index = mem(m->index, sizeof(int32_t) * m->icap, sizeof(int32_t) * need);
    m->icap = need;
    memset(m->index, 0xff, sizeof(int32_t) * need); /* 모두 -1 */
    for (int e = 0; e < m->count; e++) map_place(m, e);
}

static void map_set(Map *m, Value k, Value v) {
    uint32_t h = hash_value(k);
    int slot = map_find(m, k, h);
    if (slot >= 0) { m->entries[m->index[slot]].val = v; return; }
    if ((m->count + 1) * 2 > m->icap) map_rebuild(m);
    if (m->count == m->cap) {
        int nc = m->cap < 8 ? 8 : m->cap * 2;
        m->entries = mem(m->entries, sizeof(Entry) * m->cap, sizeof(Entry) * nc);
        m->cap = nc;
    }
    int e = m->count++;
    m->entries[e] = (Entry){k, v};
    m->live++;
    map_place(m, e);
}

static bool map_get(Map *m, Value k, Value *out) {
    int slot = map_find(m, k, hash_value(k));
    if (slot < 0) return false;
    *out = m->entries[m->index[slot]].val;
    return true;
}

static bool map_remove(Map *m, Value k) {
    int slot = map_find(m, k, hash_value(k));
    if (slot < 0) return false;
    Entry *en = &m->entries[m->index[slot]];
    en->key = UNDEF_V;
    en->val = NIL_V;
    m->live--;
    return true;
}

/* ---------- GC ---------- */
static void mark_obj(Obj *o) {
    if (o->marked) return;
    o->marked = true;
    if (o->type == O_STR) return;                 /* 문자열 안에는 다른 값이 없다 */
    if (ngray == cgray) {
        cgray = cgray < 64 ? 64 : cgray * 2;
        gray = xrealloc(gray, cgray * sizeof(Obj *));
    }
    gray[ngray++] = o;
}
static void mark_value(Value v) { if (IS_OBJ(v)) mark_obj(v.as.o); }

static void free_obj(Obj *o) {
    switch (o->type) {
    case O_STR: mem(o, sizeof(Str) + ((Str *)o)->len + 1, 0); break;
    case O_LIST: {
        List *l = (List *)o;
        mem(l->items, sizeof(Value) * l->cap, 0);
        mem(l, sizeof(List), 0);
        break;
    }
    case O_MAP: {
        Map *m = (Map *)o;
        mem(m->entries, sizeof(Entry) * m->cap, 0);
        mem(m->index, sizeof(int32_t) * m->icap, 0);
        mem(m, sizeof(Map), 0);
        break;
    }
    }
}

static void collect(void) {
    /* 1) 루트 표시: 스택, 전역 변수, 함수 상수, 내장 함수의 임시 값 */
    for (Value *p = stack; p < vm_sp; p++) mark_value(*p);
    for (int i = 0; i < nglobals; i++) mark_value(gvals[i]);
    for (int i = 0; i < nfns; i++)
        for (int k = 0; k < all_fns[i]->chunk.nconsts; k++) mark_value(all_fns[i]->chunk.consts[k]);
    for (int i = 0; i < ntmp; i++) mark_value(tmp_roots[i]);

    /* 2) 표시된 객체가 가리키는 값을 따라가며 표시 */
    while (ngray > 0) {
        Obj *o = gray[--ngray];
        if (o->type == O_LIST) {
            List *l = (List *)o;
            for (int i = 0; i < l->count; i++) mark_value(l->items[i]);
        } else if (o->type == O_MAP) {
            Map *m = (Map *)o;
            for (int i = 0; i < m->count; i++) {
                mark_value(m->entries[i].key);
                mark_value(m->entries[i].val);
            }
        }
    }

    /* 3) 표시되지 않은 객체 해제 */
    Obj **pp = &objects;
    while (*pp) {
        Obj *o = *pp;
        if (o->marked) { o->marked = false; pp = &o->next; }
        else { *pp = o->next; free_obj(o); }
    }
    next_gc = bytes_alloc * 2 < (1u << 20) ? (1u << 20) : bytes_alloc * 2;
}

/* ============================================================
 * 2. 값을 글자로 바꾸기
 * ============================================================ */
typedef struct { char *p; int len, cap; } Buf;

static void buf_add(Buf *b, const char *s, int n) {
    if (b->len + n + 1 > b->cap) {
        int nc = b->cap < 64 ? 64 : b->cap * 2;
        while (nc < b->len + n + 1) nc *= 2;
        b->p = xrealloc(b->p, nc);
        b->cap = nc;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}
static void buf_str(Buf *b, const char *s) { buf_add(b, s, (int)strlen(s)); }

static void fmt_num(double n, char *buf) {
    if (fabs(n) < 1e15 && n == (double)(long long)n) snprintf(buf, 64, "%lld", (long long)n);
    else snprintf(buf, 64, "%.14g", n);
}

/* quote: 리스트/맵 안의 문자열은 따옴표를 붙여 보여준다 */
static void buf_value(Buf *b, Value v, bool quote, int depth) {
    char tmp[64];
    switch (v.t) {
    case V_NIL:  buf_str(b, "nil"); break;
    case V_BOOL: buf_str(b, v.as.b ? "true" : "false"); break;
    case V_NUM:  fmt_num(v.as.n, tmp); buf_str(b, tmp); break;
    case V_STR:
        if (quote) buf_add(b, "\"", 1);
        buf_add(b, v.as.s->chars, v.as.s->len);
        if (quote) buf_add(b, "\"", 1);
        break;
    case V_LIST:
        if (depth > 8) { buf_str(b, "[...]"); break; }
        buf_add(b, "[", 1);
        for (int i = 0; i < v.as.l->count; i++) {
            if (i) buf_add(b, ", ", 2);
            buf_value(b, v.as.l->items[i], true, depth + 1);
        }
        buf_add(b, "]", 1);
        break;
    case V_MAP: {
        if (depth > 8) { buf_str(b, "{...}"); break; }
        buf_add(b, "{", 1);
        bool first = true;
        for (int i = 0; i < v.as.m->count; i++) {
            Entry *e = &v.as.m->entries[i];
            if (e->key.t == V_UNDEF) continue;
            if (!first) buf_add(b, ", ", 2);
            first = false;
            buf_value(b, e->key, true, depth + 1);
            buf_add(b, ": ", 2);
            buf_value(b, e->val, true, depth + 1);
        }
        buf_add(b, "}", 1);
        break;
    }
    case V_FN:     buf_str(b, "<fn "); buf_str(b, v.as.f->name); buf_str(b, ">"); break;
    case V_NATIVE: buf_str(b, "<내장 함수>"); break;
    default:       buf_str(b, "<undefined>"); break;
    }
}

static void print_value(Value v) {
    if (v.t == V_STR) { fwrite(v.as.s->chars, 1, v.as.s->len, stdout); return; }
    Buf b = {0};
    buf_value(&b, v, false, 0);
    if (b.len) fwrite(b.p, 1, b.len, stdout);
    free(b.p);
}

/* 문자열 이어붙이기 (한쪽이 문자열이 아니면 글자로 바꿔서). a, b는 루트에 있어야 한다. */
static Str *concat(Value a, Value b) {
    if (a.t == V_STR && b.t == V_STR) {
        Str *s = str_alloc(a.as.s->len + b.as.s->len);
        memcpy(s->chars, a.as.s->chars, a.as.s->len);
        memcpy(s->chars + a.as.s->len, b.as.s->chars, b.as.s->len);
        return str_seal(s);
    }
    Buf buf = {0};
    buf_value(&buf, a, false, 0);
    buf_value(&buf, b, false, 0);
    Str *s = str_new(buf.p ? buf.p : "", buf.len);
    free(buf.p);
    return s;
}

/* ============================================================
 * 2.5 JSON 변환 (to_json / from_json / Claude Code 결과 읽기)
 * ============================================================ */
static void buf_json_str(Buf *b, const char *s, int n) {
    buf_add(b, "\"", 1);
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':  buf_add(b, "\\\"", 2); break;
        case '\\': buf_add(b, "\\\\", 2); break;
        case '\n': buf_add(b, "\\n", 2); break;
        case '\r': buf_add(b, "\\r", 2); break;
        case '\t': buf_add(b, "\\t", 2); break;
        default:
            if (c < 0x20) {
                char t[8];
                snprintf(t, sizeof t, "\\u%04x", c);
                buf_add(b, t, 6);
            } else {
                buf_add(b, s + i, 1);          /* UTF-8은 그대로 */
            }
        }
    }
    buf_add(b, "\"", 1);
}

/* Myna 값 → JSON 글자. 실패하면 오류 메시지, 성공하면 NULL */
static const char *buf_json(Buf *b, Value v, int depth) {
    char tmp[64];
    if (depth > 64) return "값이 너무 깊게 중첩되었거나 자기 자신을 담고 있습니다";
    switch (v.t) {
    case V_NIL:  buf_str(b, "null"); return NULL;
    case V_BOOL: buf_str(b, v.as.b ? "true" : "false"); return NULL;
    case V_NUM:
        if (!isfinite(v.as.n)) { buf_str(b, "null"); return NULL; }
        if (fabs(v.as.n) < 1e15 && v.as.n == (double)(long long)v.as.n)
            snprintf(tmp, sizeof tmp, "%lld", (long long)v.as.n);
        else
            snprintf(tmp, sizeof tmp, "%.17g", v.as.n);
        buf_str(b, tmp);
        return NULL;
    case V_STR: buf_json_str(b, v.as.s->chars, v.as.s->len); return NULL;
    case V_LIST:
        buf_add(b, "[", 1);
        for (int i = 0; i < v.as.l->count; i++) {
            if (i) buf_add(b, ",", 1);
            const char *e = buf_json(b, v.as.l->items[i], depth + 1);
            if (e) return e;
        }
        buf_add(b, "]", 1);
        return NULL;
    case V_MAP: {
        buf_add(b, "{", 1);
        bool first = true;
        for (int i = 0; i < v.as.m->count; i++) {
            Entry *en = &v.as.m->entries[i];
            if (en->key.t == V_UNDEF) continue;
            if (!first) buf_add(b, ",", 1);
            first = false;
            if (en->key.t == V_STR) {
                buf_json_str(b, en->key.as.s->chars, en->key.as.s->len);
            } else {                            /* 숫자/불리언 키는 글자로 */
                Buf k = {0};
                buf_value(&k, en->key, false, 0);
                buf_json_str(b, k.p, k.len);
                free(k.p);
            }
            buf_add(b, ":", 1);
            const char *e = buf_json(b, en->val, depth + 1);
            if (e) return e;
        }
        buf_add(b, "}", 1);
        return NULL;
    }
    default:
        return "함수는 JSON으로 바꿀 수 없습니다";
    }
}

/* JSON 글자 → Myna 값.
 * 만드는 중인 리스트/맵/키는 tmp_roots에 올려 두어 GC로부터 보호한다. */
typedef struct { const char *p, *end; const char *err; } JP;

static void jp_ws(JP *j) {
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
}
static int jp_hex4(JP *j) {
    if (j->end - j->p < 4) return -1;
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = j->p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0';
        else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
        else return -1;
    }
    j->p += 4;
    return v;
}
static void buf_utf8(Buf *b, unsigned cp) {
    char t[4];
    int n;
    if (cp < 0x80) { t[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { t[0] = (char)(0xC0 | (cp >> 6)); t[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) {
        t[0] = (char)(0xE0 | (cp >> 12)); t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[2] = (char)(0x80 | (cp & 0x3F)); n = 3;
    } else {
        t[0] = (char)(0xF0 | (cp >> 18)); t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        t[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[3] = (char)(0x80 | (cp & 0x3F)); n = 4;
    }
    buf_add(b, t, n);
}
static Str *jp_string(JP *j) {
    j->p++;                                     /* 여는 따옴표 */
    Buf b = {0};
    while (j->p < j->end && *j->p != '"') {
        char c = *j->p++;
        if (c != '\\') { buf_add(&b, &c, 1); continue; }
        if (j->p >= j->end) break;
        char e = *j->p++;
        switch (e) {
        case 'n': buf_add(&b, "\n", 1); break;
        case 't': buf_add(&b, "\t", 1); break;
        case 'r': buf_add(&b, "\r", 1); break;
        case 'b': buf_add(&b, "\b", 1); break;
        case 'f': buf_add(&b, "\f", 1); break;
        case '/': case '"': case '\\': buf_add(&b, &e, 1); break;
        case 'u': {
            int cp = jp_hex4(j);
            if (cp < 0) { j->err = "잘못된 \\u 이스케이프입니다"; free(b.p); return NULL; }
            if (cp >= 0xD800 && cp <= 0xDBFF && j->end - j->p >= 6 && j->p[0] == '\\' && j->p[1] == 'u') {
                j->p += 2;
                int lo = jp_hex4(j);
                if (lo >= 0xDC00 && lo <= 0xDFFF) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            }
            buf_utf8(&b, (unsigned)cp);
            break;
        }
        default:
            j->err = "잘못된 이스케이프입니다";
            free(b.p);
            return NULL;
        }
    }
    if (j->p >= j->end) { j->err = "문자열이 닫히지 않았습니다"; free(b.p); return NULL; }
    j->p++;                                     /* 닫는 따옴표 */
    Str *s = str_new(b.p ? b.p : "", b.len);
    free(b.p);
    return s;
}
static bool jp_lit(JP *j, const char *w) {
    size_t n = strlen(w);
    if ((size_t)(j->end - j->p) < n || memcmp(j->p, w, n) != 0) return false;
    j->p += n;
    return true;
}
static bool jp_value(JP *j, Value *out, int depth) {
    if (depth > 200) { j->err = "JSON이 너무 깊게 중첩되었습니다"; return false; }
    jp_ws(j);
    if (j->p >= j->end) { j->err = "JSON이 중간에 끝났습니다"; return false; }
    char c = *j->p;
    if (c == '"') {
        Str *s = jp_string(j);
        if (!s) return false;
        *out = STR_V(s);
        return true;
    }
    if (c == '[') {
        j->p++;
        List *l = list_new();
        tmp_push(LIST_V(l));
        jp_ws(j);
        if (j->p < j->end && *j->p == ']') { j->p++; tmp_pop(); *out = LIST_V(l); return true; }
        for (;;) {
            Value v;
            if (!jp_value(j, &v, depth + 1)) { tmp_pop(); return false; }
            list_push(l, v);
            jp_ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == ']') { j->p++; break; }
            j->err = "리스트에 ',' 또는 ']'가 필요합니다";
            tmp_pop();
            return false;
        }
        tmp_pop();
        *out = LIST_V(l);
        return true;
    }
    if (c == '{') {
        j->p++;
        Map *m = map_new();
        tmp_push(MAP_V(m));
        jp_ws(j);
        if (j->p < j->end && *j->p == '}') { j->p++; tmp_pop(); *out = MAP_V(m); return true; }
        for (;;) {
            jp_ws(j);
            if (j->p >= j->end || *j->p != '"') { j->err = "객체의 키는 문자열이어야 합니다"; tmp_pop(); return false; }
            Str *k = jp_string(j);
            if (!k) { tmp_pop(); return false; }
            tmp_push(STR_V(k));
            jp_ws(j);
            if (j->p >= j->end || *j->p != ':') { j->err = "키 뒤에 ':'가 필요합니다"; tmp_pop(); tmp_pop(); return false; }
            j->p++;
            Value v;
            if (!jp_value(j, &v, depth + 1)) { tmp_pop(); tmp_pop(); return false; }
            map_set(m, STR_V(k), v);
            tmp_pop();
            jp_ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == '}') { j->p++; break; }
            j->err = "객체에 ',' 또는 '}'가 필요합니다";
            tmp_pop();
            return false;
        }
        tmp_pop();
        *out = MAP_V(m);
        return true;
    }
    if (jp_lit(j, "true"))  { *out = BOOL_V(true); return true; }
    if (jp_lit(j, "false")) { *out = BOOL_V(false); return true; }
    if (jp_lit(j, "null"))  { *out = NIL_V; return true; }
    if (c == '-' || (c >= '0' && c <= '9')) {
        char *e;
        double d = strtod(j->p, &e);          /* 입력은 항상 '\0'으로 끝난다 */
        if (e == j->p || e > j->end) { j->err = "잘못된 숫자입니다"; return false; }
        j->p = e;
        *out = NUM_V(d);
        return true;
    }
    j->err = "알 수 없는 JSON 값입니다";
    return false;
}
/* 성공하면 true. *out은 루트에 없으므로, 받은 쪽이 객체를 더 만들기 전에 보호해야 한다. */
static bool json_decode(const char *s, int n, Value *out, const char **err) {
    JP j = {s, s + n, NULL};
    if (!jp_value(&j, out, 0)) { *err = j.err; return false; }
    jp_ws(&j);
    if (j.p != j.end) { *err = "JSON 뒤에 남은 글자가 있습니다"; return false; }
    return true;
}

/* ============================================================
 * 2.6 유형 (변수 표기, 실행 시 검사, Claude 결과 형식에 함께 쓰인다)
 *
 * 유형은 Myna 값으로 표현한다:
 *   "int" "number" "string" "bool" "any" "list" "map" "fn"   기본 유형 (문자열)
 *   "a|b|c"           선택지 (문자열)
 *   [T]               T의 리스트 (원소 1개짜리 리스트)
 *   [nil, T]          T 또는 nil  (T? 로 적는다)
 *   {키: T, ...}      이 키들을 가진 맵
 * ============================================================ */
static const char *value_type_name(Value v) {
    static const char *names[] = {"nil", "bool", "number", "string", "list", "map", "function", "function", "undefined"};
    return names[v.t];
}

static bool is_optional_type(Value spec) {
    return spec.t == V_LIST && spec.as.l->count == 2 && spec.as.l->items[0].t == V_NIL;
}

/* 기본 유형 이름인지 */
static bool is_prim_type(const char *s, int n) {
    static const char *names[] = {"string", "number", "int", "bool", "any", "list", "map", "fn"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if ((int)strlen(names[i]) == n && memcmp(names[i], s, n) == 0) return true;
    return false;
}

static bool prim_matches(Value v, const char *s, int n) {
    switch (n) {
    case 6: return s[0] == 's' ? v.t == V_STR : v.t == V_NUM;             /* string, number */
    case 3:
        if (s[0] == 'i') return v.t == V_NUM && v.as.n >= -9.2e18 && v.as.n <= 9.2e18 &&
                                v.as.n == (double)(int64_t)v.as.n;                /* int */
        if (s[0] == 'a') return true;                                     /* any */
        return v.t == V_MAP;                                              /* map */
    case 4: return s[0] == 'b' ? v.t == V_BOOL : v.t == V_LIST;           /* bool, list */
    case 2: return v.t == V_FN || v.t == V_NATIVE;                        /* fn */
    default: return false;
    }
}

/* 값이 유형에 맞는지 */
static bool type_matches(Value v, Value spec) {
    if (spec.t == V_STR) {
        const char *s = spec.as.s->chars;
        int n = spec.as.s->len;
        if (!memchr(s, '|', n)) return prim_matches(v, s, n);
        if (v.t != V_STR) return false;
        const char *p = s, *end = s + n;           /* 선택지 중 하나인지 */
        for (;;) {
            const char *bar = memchr(p, '|', end - p);
            const char *q = bar ? bar : end;
            const char *x = p, *z = q;
            while (x < z && *x == ' ') x++;
            while (z > x && z[-1] == ' ') z--;
            if (z - x == v.as.s->len && memcmp(x, v.as.s->chars, z - x) == 0) return true;
            if (!bar) return false;
            p = bar + 1;
        }
    }
    if (spec.t == V_LIST) {
        if (is_optional_type(spec)) return v.t == V_NIL || type_matches(v, spec.as.l->items[1]);
        if (v.t != V_LIST) return false;
        for (int i = 0; i < v.as.l->count; i++)
            if (!type_matches(v.as.l->items[i], spec.as.l->items[0])) return false;
        return true;
    }
    if (spec.t == V_MAP) {
        if (v.t != V_MAP) return false;
        for (int i = 0; i < spec.as.m->count; i++) {
            Entry *en = &spec.as.m->entries[i];
            if (en->key.t == V_UNDEF) continue;
            Value got = NIL_V;
            map_get(v.as.m, en->key, &got);        /* 없는 키는 nil로 보고 검사 (T? 키는 생략 가능) */
            if (!type_matches(got, en->val)) return false;
        }
        return true;
    }
    return false;
}

/* 기본 유형은 컴파일할 때 1바이트 태그로 바꿔 명령어에 넣는다 (VM이 글자를 해석하지 않도록) */
enum { TT_COMPLEX, TT_STRING, TT_NUMBER, TT_INT, TT_BOOL, TT_ANY, TT_LIST, TT_MAP, TT_FN };
static int type_tag(Value spec) {
    if (spec.t != V_STR) return TT_COMPLEX;
    static const char *names[] = {"string", "number", "int", "bool", "any", "list", "map", "fn"};
    for (int i = 0; i < 8; i++)
        if (strcmp(spec.as.s->chars, names[i]) == 0) return TT_STRING + i;
    return TT_COMPLEX;
}
static inline bool is_int_num(double d) { return d >= -9.2e18 && d <= 9.2e18 && d == (double)(int64_t)d; }
static inline bool fast_type_check(int tag, Value v, Value spec) {
    switch (tag) {
    case TT_STRING: return v.t == V_STR;
    case TT_NUMBER: return v.t == V_NUM;
    case TT_INT:    return v.t == V_NUM && is_int_num(v.as.n);
    case TT_BOOL:   return v.t == V_BOOL;
    case TT_ANY:    return true;
    case TT_LIST:   return v.t == V_LIST;
    case TT_MAP:    return v.t == V_MAP;
    case TT_FN:     return v.t == V_FN || v.t == V_NATIVE;
    default:        return type_matches(v, spec);
    }
}

/* 유형을 사람이 읽는 글자로: [string], {이름: string, 나이: int?}, "a"|"b" */
static void type_to_str(Buf *b, Value spec) {
    if (spec.t == V_STR) {
        const char *s = spec.as.s->chars;
        int n = spec.as.s->len;
        if (!memchr(s, '|', n)) { buf_add(b, s, n); return; }
        for (int i = 0, start = 0; i <= n; i++) {
            if (i < n && s[i] != '|') continue;
            if (start) buf_add(b, "|", 1);
            buf_add(b, "\"", 1);
            buf_add(b, s + start, i - start);
            buf_add(b, "\"", 1);
            start = i + 1;
        }
        return;
    }
    if (spec.t == V_LIST) {
        if (is_optional_type(spec)) { type_to_str(b, spec.as.l->items[1]); buf_add(b, "?", 1); return; }
        buf_add(b, "[", 1);
        if (spec.as.l->count > 0) type_to_str(b, spec.as.l->items[0]);
        buf_add(b, "]", 1);
        return;
    }
    if (spec.t == V_MAP) {
        buf_add(b, "{", 1);
        bool first = true;
        for (int i = 0; i < spec.as.m->count; i++) {
            Entry *en = &spec.as.m->entries[i];
            if (en->key.t == V_UNDEF) continue;
            if (!first) buf_add(b, ", ", 2);
            first = false;
            buf_value(b, en->key, false, 0);
            buf_add(b, ": ", 2);
            type_to_str(b, en->val);
        }
        buf_add(b, "}", 1);
        return;
    }
    buf_str(b, "?");
}

/* 유형 → JSON Schema (Claude Code에 결과 형식을 알려줄 때). 실패하면 오류 메시지 */
static const char *type_schema(Buf *b, Value spec, int depth) {
    static char msg[200];
    if (depth > 32) return "결과 유형이 너무 깊게 중첩되었습니다";
    if (spec.t == V_STR) {
        const char *s = spec.as.s->chars;
        int n = spec.as.s->len;
        if (memchr(s, '|', n)) {               /* "a|b|c" → 선택지 */
            buf_str(b, "{\"type\":\"string\",\"enum\":[");
            int start = 0;
            bool first = true;
            for (int i = 0; i <= n; i++) {
                if (i < n && s[i] != '|') continue;
                int x = start, z = i;
                while (x < z && s[x] == ' ') x++;
                while (z > x && s[z - 1] == ' ') z--;
                if (z == x) return "선택지(\"a|b|c\") 중에 빈 항목이 있습니다";
                if (!first) buf_add(b, ",", 1);
                first = false;
                buf_json_str(b, s + x, z - x);
                start = i + 1;
            }
            buf_str(b, "]}");
            return NULL;
        }
        if (strcmp(s, "string") == 0)      buf_str(b, "{\"type\":\"string\"}");
        else if (strcmp(s, "number") == 0) buf_str(b, "{\"type\":\"number\"}");
        else if (strcmp(s, "int") == 0)    buf_str(b, "{\"type\":\"integer\"}");
        else if (strcmp(s, "bool") == 0)   buf_str(b, "{\"type\":\"boolean\"}");
        else if (strcmp(s, "list") == 0)   buf_str(b, "{\"type\":\"array\"}");
        else if (strcmp(s, "map") == 0)    buf_str(b, "{\"type\":\"object\"}");
        else if (strcmp(s, "any") == 0 || strcmp(s, "fn") == 0) {
            return "Claude의 결과 유형에는 any와 fn을 쓸 수 없습니다";
        } else {
            snprintf(msg, sizeof msg, "알 수 없는 결과 유형입니다: \"%.40s\" (string, number, int, bool, \"a|b\", [유형], {키: 유형})", s);
            return msg;
        }
        return NULL;
    }
    if (spec.t == V_LIST) {
        if (is_optional_type(spec)) {
            buf_str(b, "{\"anyOf\":[");
            const char *e = type_schema(b, spec.as.l->items[1], depth + 1);
            if (e) return e;
            buf_str(b, ",{\"type\":\"null\"}]}");
            return NULL;
        }
        if (spec.as.l->count != 1) return "리스트 유형은 [\"string\"]처럼 원소 유형 하나만 담아야 합니다";
        buf_str(b, "{\"type\":\"array\",\"items\":");
        const char *e = type_schema(b, spec.as.l->items[0], depth + 1);
        if (e) return e;
        buf_add(b, "}", 1);
        return NULL;
    }
    if (spec.t == V_MAP) {
        Map *m = spec.as.m;
        if (m->live == 0) return "맵 유형에는 키를 하나 이상 적어야 합니다";
        buf_str(b, "{\"type\":\"object\",\"properties\":{");
        bool first = true;
        for (int i = 0; i < m->count; i++) {
            Entry *en = &m->entries[i];
            if (en->key.t == V_UNDEF) continue;
            if (en->key.t != V_STR) return "맵 유형의 키는 문자열이어야 합니다";
            if (!first) buf_add(b, ",", 1);
            first = false;
            buf_json_str(b, en->key.as.s->chars, en->key.as.s->len);
            buf_add(b, ":", 1);
            const char *e = type_schema(b, en->val, depth + 1);
            if (e) return e;
        }
        buf_str(b, "},\"required\":[");
        first = true;
        for (int i = 0; i < m->count; i++) {
            Entry *en = &m->entries[i];
            if (en->key.t == V_UNDEF) continue;
            if (!first) buf_add(b, ",", 1);
            first = false;
            buf_json_str(b, en->key.as.s->chars, en->key.as.s->len);
        }
        buf_str(b, "],\"additionalProperties\":false}");
        return NULL;
    }
    return "결과 유형은 문자열(\"number\" 등), 리스트([유형]), 맵({키: 유형})으로 적어야 합니다";
}

/* by 에이전트 함수가 부르는 내장 함수 (아래에서 정의) */
static bool n_claude(int argc, Value *a, Value *out);
static bool n_codex(int argc, Value *a, Value *out);
static bool n_to_json(int argc, Value *a, Value *out);

/* ============================================================
 * 3. 바이트코드
 * ============================================================ */
/* 피연산자 형식 (역어셈블러용) */
enum { F_NONE, F_U8, F_CONST, F_GLOBAL, F_FWD, F_BACK, F_U8FWD, F_U8BACK, F_COUNT, F_KFWD, F_CHECK, F_CHECKL };

#define OPCODES(X)                                                                        \
    X(OP_CONST, F_CONST) X(OP_NIL, F_NONE) X(OP_TRUE, F_NONE) X(OP_FALSE, F_NONE)         \
    X(OP_POP, F_NONE) X(OP_POPN, F_U8) X(OP_DUP2, F_NONE)                                 \
    X(OP_GET_LOCAL, F_U8) X(OP_SET_LOCAL, F_U8) X(OP_SET_LOCAL_POP, F_U8)                 \
    X(OP_GET_GLOBAL, F_GLOBAL) X(OP_SET_GLOBAL, F_GLOBAL) X(OP_SET_GLOBAL_POP, F_GLOBAL)  \
    X(OP_DEF_GLOBAL, F_GLOBAL)                                                            \
    X(OP_ADD, F_NONE) X(OP_SUB, F_NONE) X(OP_MUL, F_NONE) X(OP_DIV, F_NONE)               \
    X(OP_MOD, F_NONE) X(OP_NEG, F_NONE) X(OP_NOT, F_NONE)                                 \
    X(OP_EQ, F_NONE) X(OP_NE, F_NONE) X(OP_LT, F_NONE) X(OP_LE, F_NONE)                   \
    X(OP_GT, F_NONE) X(OP_GE, F_NONE) X(OP_IN, F_NONE)                                    \
    X(OP_ADD_K, F_CONST) X(OP_SUB_K, F_CONST) X(OP_MUL_K, F_CONST) X(OP_DIV_K, F_CONST)   \
    X(OP_MOD_K, F_CONST) X(OP_LT_K, F_CONST) X(OP_LE_K, F_CONST) X(OP_GT_K, F_CONST)      \
    X(OP_GE_K, F_CONST)                                                                   \
    X(OP_JUMP, F_FWD) X(OP_JUMP_IF_FALSE, F_FWD) X(OP_AND, F_FWD) X(OP_OR, F_FWD)         \
    X(OP_LOOP, F_BACK)                                                                    \
    X(OP_JLT, F_FWD) X(OP_JLE, F_FWD) X(OP_JGT, F_FWD) X(OP_JGE, F_FWD)                   \
    X(OP_JLT_K, F_KFWD) X(OP_JLE_K, F_KFWD) X(OP_JGT_K, F_KFWD) X(OP_JGE_K, F_KFWD)       \
    X(OP_FOR_PREP, F_U8FWD) X(OP_FOR_STEP, F_U8BACK) X(OP_ITER, F_U8FWD)                  \
    X(OP_LIST, F_COUNT) X(OP_MAP, F_COUNT) X(OP_INDEX_GET, F_NONE) X(OP_INDEX_SET, F_NONE) \
    X(OP_CALL, F_U8) X(OP_RETURN, F_NONE) X(OP_PRINT, F_U8)                                \
    X(OP_CHECK, F_CHECK) X(OP_CHECK_LOCAL, F_CHECKL)

#define X(o, f) o,
typedef enum { OPCODES(X) } Op;
#undef X
#define X(o, f) #o,
static const char *op_names[] = { OPCODES(X) };
#undef X
#define X(o, f) f,
static const uint8_t op_fmt[] = { OPCODES(X) };
#undef X

static void chunk_write(Chunk *c, uint8_t b, int line) {
    if (c->count == c->cap) {
        c->cap = c->cap < 16 ? 16 : c->cap * 2;
        c->code = xrealloc(c->code, c->cap);
        c->lines = xrealloc(c->lines, c->cap * sizeof(int));
    }
    c->code[c->count] = b;
    c->lines[c->count] = line;
    c->count++;
}

static int chunk_const(Chunk *c, Value v) {
    if (c->nconsts == c->cconsts) {
        c->cconsts = c->cconsts < 8 ? 8 : c->cconsts * 2;
        c->consts = xrealloc(c->consts, c->cconsts * sizeof(Value));
    }
    c->consts[c->nconsts] = v;
    return c->nconsts++;
}

static Fn *fn_new(const char *name, int len) {
    Fn *f = xrealloc(NULL, sizeof(Fn));
    memset(f, 0, sizeof(Fn));
    f->name = xstrndup(name, len);
    if (nfns == cfns) {
        cfns = cfns < 16 ? 16 : cfns * 2;
        all_fns = xrealloc(all_fns, cfns * sizeof(Fn *));
    }
    all_fns[nfns++] = f;
    return f;
}

static int global_slot(const char *s, int len) {
    for (int i = 0; i < nglobals; i++)
        if ((int)strlen(gnames[i]) == len && memcmp(gnames[i], s, len) == 0) return i;
    if (nglobals == 0xffff) { fprintf(stderr, "전역 변수가 너무 많습니다\n"); exit(65); }
    if (nglobals == cglobals) {
        cglobals = cglobals < 16 ? 16 : cglobals * 2;
        gnames = xrealloc(gnames, cglobals * sizeof(char *));
        gvals = xrealloc(gvals, cglobals * sizeof(Value));
        gtypes = xrealloc(gtypes, cglobals * sizeof(Value));
    }
    gnames[nglobals] = xstrndup(s, len);
    gvals[nglobals] = UNDEF_V;
    gtypes[nglobals] = UNDEF_V;
    return nglobals++;
}

/* ============================================================
 * 4. 렉서: 소스 문자열 → 토큰
 * ============================================================ */
typedef enum {
    T_LPAREN, T_RPAREN, T_LBRACE, T_RBRACE, T_LBRACKET, T_RBRACKET,
    T_COMMA, T_COLON, T_DOT, T_DOTDOT, T_PIPE, T_QUESTION, T_ARROW,
    T_PLUS, T_MINUS, T_STAR, T_SLASH, T_PERCENT,
    T_PLUSEQ, T_MINUSEQ, T_STAREQ, T_SLASHEQ,
    T_EQ, T_EQEQ, T_BANGEQ, T_LT, T_LE, T_GT, T_GE,
    T_IDENT, T_STRING, T_NUMBER,
    T_AND, T_BREAK, T_BY, T_CONTINUE, T_ELSE, T_FALSE, T_FN, T_FOR, T_IF, T_IN, T_LET,
    T_NIL, T_NOT, T_OR, T_PRINT, T_RETURN, T_TRUE, T_WHILE,
    T_ERROR, T_EOF
} TType;

typedef struct { TType type; const char *start; int len; int line; } Token;

static struct { const char *start, *cur; int line; } L;

static void lex_init(const char *src) { L.start = L.cur = src; L.line = 1; }
static bool at_end(void) { return *L.cur == '\0'; }
static char adv(void) { return *L.cur++; }
static char peek(void) { return *L.cur; }
static char peek2(void) { return at_end() ? '\0' : L.cur[1]; }
static bool lmatch(char c) { if (*L.cur != c || at_end()) return false; L.cur++; return true; }

static Token make(TType t) { return (Token){t, L.start, (int)(L.cur - L.start), L.line}; }
static Token err_tok(const char *m) { return (Token){T_ERROR, m, (int)strlen(m), L.line}; }

/* 0x80 이상 바이트도 글자로 인정 → 한글 변수 이름 가능 */
static bool is_alpha(char c) { return isalpha((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; }
static bool is_digit(char c) { return c >= '0' && c <= '9'; }

static void skip_ws(void) {
    for (;;) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\r') adv();
        else if (c == '\n') { L.line++; adv(); }
        else if (c == '#') { while (peek() != '\n' && !at_end()) adv(); }
        else return;
    }
}

static TType keyword(const char *s, int n) {
    static const struct { const char *k; TType t; } kw[] = {
        {"and", T_AND}, {"break", T_BREAK}, {"by", T_BY}, {"continue", T_CONTINUE}, {"else", T_ELSE},
        {"false", T_FALSE}, {"fn", T_FN}, {"for", T_FOR}, {"if", T_IF}, {"in", T_IN},
        {"let", T_LET}, {"nil", T_NIL}, {"not", T_NOT}, {"or", T_OR}, {"print", T_PRINT},
        {"return", T_RETURN}, {"true", T_TRUE}, {"while", T_WHILE},
    };
    for (size_t i = 0; i < sizeof kw / sizeof kw[0]; i++)
        if ((int)strlen(kw[i].k) == n && memcmp(kw[i].k, s, n) == 0) return kw[i].t;
    return T_IDENT;
}

/* by 블록의 프롬프트 원문 읽기. '{' 바로 뒤에서 시작해 짝이 맞는 '}'까지 읽는다.
 * 안쪽의 { } 는 짝을 세어 그대로 두고, \{ 와 \} 는 짝을 세지 않는 글자로 넣는다.
 * 닫는 '}'를 찾지 못하면 false */
static bool lex_raw_block(Buf *out) {
    int depth = 1;
    for (;;) {
        char c = peek();
        if (c == '\0') return false;
        if (c == '\\' && (L.cur[1] == '{' || L.cur[1] == '}')) {
            buf_add(out, L.cur + 1, 1);
            L.cur += 2;
            continue;
        }
        if (c == '{') depth++;
        else if (c == '}' && --depth == 0) { L.start = L.cur; adv(); return true; }
        else if (c == '\n') L.line++;
        buf_add(out, &c, 1);
        adv();
    }
}

/* 프롬프트 원문 다듬기: 앞뒤 빈 줄을 지우고, 줄들이 공통으로 가진 들여쓰기를 뺀다 */
static void dedent(Buf *in, Buf *out) {
    const char *p = in->p ? in->p : "", *end = p + in->len;
    while (end > p && isspace((unsigned char)end[-1])) end--;
    for (;;) {                                  /* 앞쪽의 빈 줄 건너뛰기 */
        const char *q = p;
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r')) q++;
        if (q < end && *q == '\n') p = q + 1; else break;
    }
    /* '{' 와 같은 줄에서 시작한 첫 줄은 들여쓰기 계산에서 뺀다 */
    bool inline_first = in->p && p == in->p;
    if (inline_first) while (p < end && (*p == ' ' || *p == '\t')) p++;
    int min = -1;
    const char *line = p;
    bool first = true;
    while (line < end) {
        const char *q = line;
        while (q < end && (*q == ' ' || *q == '\t')) q++;
        bool blank = q == end || *q == '\n' || *q == '\r';
        if (!blank && !(first && inline_first) && (min < 0 || q - line < min)) min = (int)(q - line);
        while (q < end && *q != '\n') q++;
        line = q < end ? q + 1 : end;
        first = false;
    }
    if (min < 0) min = 0;
    line = p;
    first = true;
    while (line < end) {
        const char *q = line, *eol;
        if (!(first && inline_first))
            for (int i = 0; i < min && q < end && (*q == ' ' || *q == '\t'); i++) q++;
        eol = q;
        while (eol < end && *eol != '\n') eol++;
        const char *trim = eol;
        while (trim > q && (trim[-1] == ' ' || trim[-1] == '\t' || trim[-1] == '\r')) trim--;
        buf_add(out, q, (int)(trim - q));
        if (eol < end) buf_add(out, "\n", 1);
        line = eol < end ? eol + 1 : end;
        first = false;
    }
}

static Token lex(void) {
    skip_ws();
    L.start = L.cur;
    if (at_end()) return make(T_EOF);
    char c = adv();

    if (is_alpha(c)) {
        while (is_alpha(peek()) || is_digit(peek())) adv();
        return make(keyword(L.start, (int)(L.cur - L.start)));
    }
    if (is_digit(c)) {
        while (is_digit(peek())) adv();
        /* "0..10"의 점은 소수점이 아니다: 점 다음이 숫자일 때만 소수 */
        if (peek() == '.' && is_digit(peek2())) {
            adv();
            while (is_digit(peek())) adv();
        }
        return make(T_NUMBER);
    }
    switch (c) {
    case '(': return make(T_LPAREN);
    case ')': return make(T_RPAREN);
    case '{': return make(T_LBRACE);
    case '}': return make(T_RBRACE);
    case '[': return make(T_LBRACKET);
    case ']': return make(T_RBRACKET);
    case ',': return make(T_COMMA);
    case ':': return make(T_COLON);
    case '%': return make(T_PERCENT);
    case '+': return make(lmatch('=') ? T_PLUSEQ : T_PLUS);
    case '-':
        if (lmatch('>')) return make(T_ARROW);
        return make(lmatch('=') ? T_MINUSEQ : T_MINUS);
    case '|': return make(T_PIPE);
    case '?': return make(T_QUESTION);
    case '*': return make(lmatch('=') ? T_STAREQ : T_STAR);
    case '/': return make(lmatch('=') ? T_SLASHEQ : T_SLASH);
    case '.': return make(lmatch('.') ? T_DOTDOT : T_DOT);
    case '=': return make(lmatch('=') ? T_EQEQ : T_EQ);
    case '<': return make(lmatch('=') ? T_LE : T_LT);
    case '>': return make(lmatch('=') ? T_GE : T_GT);
    case '!':
        if (lmatch('=')) return make(T_BANGEQ);
        return err_tok("'!' 대신 'not'을 쓰세요");
    case '"':
        while (peek() != '"' && !at_end()) {
            if (peek() == '\n') L.line++;
            if (peek() == '\\' && peek2() != '\0') adv();
            adv();
        }
        if (at_end()) return err_tok("문자열이 닫히지 않았습니다");
        adv();
        return make(T_STRING);
    }
    return err_tok("알 수 없는 문자입니다");
}

/* ============================================================
 * 5. 컴파일러: 토큰 → 바이트코드 (한 번 훑으면서 바로 생성)
 * ============================================================ */
typedef struct { Token cur, prev; bool had_error, panic; } Parser;
static Parser P;

typedef struct { Token name; int depth; Value type; } Local;   /* type: 없으면 V_UNDEF */

/* 반복문 하나의 정보: break/continue 점프를 모았다가 나중에 위치를 채운다 */
typedef struct Loop {
    struct Loop *outer;
    int depth;                          /* 반복문이 시작된 스코프 깊이 */
    int nbreaks, nconts;
    int breaks[128], conts[128];
} Loop;

typedef struct Compiler {
    struct Compiler *enclosing;
    Fn *fn;
    Local locals[256];
    int nlocals, depth;
    int last_op;        /* 마지막 명령어의 시작 위치 (명령어 합치기용) */
    int last_target;    /* 가장 최근 점프 도착 위치: 여기 놓일 명령어는 앞과 합치면 안 된다 */
    Loop *loop;
    Value ret_type;     /* 반환 유형 (없으면 V_UNDEF) */
} Compiler;
static Compiler *C;

static void error_at(Token *t, const char *msg) {
    if (P.panic) return;
    P.panic = P.had_error = true;
    fprintf(stderr, "[%d번째 줄] 오류", t->line);
    if (t->type == T_EOF) fprintf(stderr, " (파일 끝)");
    else if (t->type != T_ERROR) fprintf(stderr, " ('%.*s' 근처)", t->len, t->start);
    fprintf(stderr, ": %s\n", msg);
}
static void error(const char *m) { error_at(&P.prev, m); }
static void error_cur(const char *m) { error_at(&P.cur, m); }

static void advance(void) {
    P.prev = P.cur;
    for (;;) {
        P.cur = lex();
        if (P.cur.type != T_ERROR) break;
        error_cur(P.cur.start);
    }
}
static bool check(TType t) { return P.cur.type == t; }
static bool match(TType t) { if (!check(t)) return false; advance(); return true; }
static void consume(TType t, const char *m) { if (check(t)) advance(); else error_cur(m); }

static Chunk *chunk(void) { return &C->fn->chunk; }
static void emit(uint8_t b) { chunk_write(chunk(), b, P.prev.line); }
static void emit16(int v) { emit((v >> 8) & 0xff); emit(v & 0xff); }
static int rd16(const uint8_t *p) { return (p[0] << 8) | p[1]; }

/* 명령어 시작은 반드시 op()로 넣는다 (마지막 명령어 위치를 기억하기 위해) */
static void op(uint8_t o) { C->last_op = chunk()->count; emit(o); }
static void op8(uint8_t o, int a) { op(o); emit((uint8_t)a); }
static void op16(uint8_t o, int a) { op(o); emit16(a); }

static int mark_target(void) { C->last_target = chunk()->count; return C->last_target; }

/* 합쳐도 되는 마지막 명령어의 opcode, 없으면 -1 */
static int last_instr(void) {
    if (C->last_op < 0 || C->last_target == chunk()->count) return -1;
    return chunk()->code[C->last_op];
}
static int last_arg16(int at) { return rd16(&chunk()->code[C->last_op + at]); }
static void drop_last(void) { chunk()->count = C->last_op; C->last_op = -1; }

static int make_const(Value v) {
    int i = chunk_const(chunk(), v);
    if (i > 0xffff) { error("상수가 너무 많습니다"); return 0; }
    return i;
}
static void emit_const(Value v) { op16(OP_CONST, make_const(v)); }

static int emit_jump(uint8_t o) { op16(o, 0xffff); return chunk()->count - 2; }
static void patch_jump(int at) {
    int d = chunk()->count - at - 2;
    if (d > 0xffff) error("점프 거리가 너무 깁니다");
    mark_target();
    chunk()->code[at] = (d >> 8) & 0xff;
    chunk()->code[at + 1] = d & 0xff;
}
static void emit_loop(int start) {
    op(OP_LOOP);
    int d = chunk()->count - start + 2;
    if (d > 0xffff) error("반복문 본문이 너무 깁니다");
    emit16(d);
}

/* 조건이 거짓이면 점프. 조건의 마지막이 비교면 비교와 점프를 하나로 합친다. */
static int emit_cond_jump(void) {
    int last = last_instr();
    int k;
    switch (last) {
    case OP_LT: drop_last(); return emit_jump(OP_JLT);
    case OP_LE: drop_last(); return emit_jump(OP_JLE);
    case OP_GT: drop_last(); return emit_jump(OP_JGT);
    case OP_GE: drop_last(); return emit_jump(OP_JGE);
    case OP_LT_K: case OP_LE_K: case OP_GT_K: case OP_GE_K:
        k = last_arg16(1);
        drop_last();
        op16(last == OP_LT_K ? OP_JLT_K : last == OP_LE_K ? OP_JLE_K : last == OP_GT_K ? OP_JGT_K : OP_JGE_K, k);
        emit16(0xffff);
        return chunk()->count - 2;
    default:
        return emit_jump(OP_JUMP_IF_FALSE);
    }
}

static void compiler_init(Compiler *c, const char *name, int len) {
    c->enclosing = C;
    c->fn = fn_new(name, len);
    c->nlocals = 0;
    c->depth = 0;
    c->last_op = -1;
    c->last_target = -1;
    c->loop = NULL;
    c->ret_type = UNDEF_V;
    /* 0번 칸은 호출된 함수 자신이 차지한다 (이름 없음 → 참조 불가) */
    c->locals[c->nlocals++] = (Local){{T_IDENT, "", 0, 0}, 0, UNDEF_V};
    C = c;
}
static void emit_return_check(void);
static Fn *compiler_end(void) {
    op(OP_NIL);
    emit_return_check();               /* 끝까지 return 없이 오면 nil을 돌려준다 */
    op(OP_RETURN);
    Fn *f = C->fn;
    C = C->enclosing;
    return f;
}

/* depth보다 깊은 지역 변수를 스택에서 내리는 코드 (컴파일러의 변수 목록은 그대로) */
static void emit_pops_above(int depth) {
    int n = 0;
    for (int i = C->nlocals - 1; i >= 0 && C->locals[i].depth > depth; i--) n++;
    if (n == 1) op(OP_POP);
    else if (n > 1) op8(OP_POPN, n);
}
static void begin_scope(void) { C->depth++; }
static void end_scope(void) {
    C->depth--;
    emit_pops_above(C->depth);
    while (C->nlocals > 0 && C->locals[C->nlocals - 1].depth > C->depth) C->nlocals--;
}
static void add_local_typed(Token name, Value type) {
    if (C->nlocals == 256) { error("한 함수 안의 지역 변수가 너무 많습니다"); return; }
    C->locals[C->nlocals++] = (Local){name, C->depth, type};
}
static void add_local(Token name) { add_local_typed(name, UNDEF_V); }
static Token synthetic(const char *s) { return (Token){T_IDENT, s, (int)strlen(s), P.prev.line}; }
static int resolve_local(Token *name) {
    for (int i = C->nlocals - 1; i >= 0; i--) {
        Local *l = &C->locals[i];
        if (l->name.len == name->len && memcmp(l->name.start, name->start, name->len) == 0) return i;
    }
    return -1;
}

/* ---------- 유형 표기 ----------
 * int number string bool any list map fn,  [T],  {키: T},  "a"|"b",  T?   */
static Value parse_type(void) {
    Value t;
    if (match(T_LBRACKET)) {
        Value inner = parse_type();
        consume(T_RBRACKET, "리스트 유형 끝에 ']'가 필요합니다");
        List *l = list_new();
        list_push(l, inner);
        t = LIST_V(l);
    } else if (match(T_LBRACE)) {
        Map *m = map_new();
        while (!check(T_RBRACE) && !check(T_EOF)) {
            Str *k;
            if (match(T_IDENT)) k = str_new(P.prev.start, P.prev.len);
            else if (match(T_STRING)) k = str_new(P.prev.start + 1, P.prev.len - 2);
            else { error_cur("맵 유형의 키 이름이 필요합니다"); break; }
            consume(T_COLON, "맵 유형의 키 뒤에 ':'가 필요합니다");
            map_set(m, STR_V(k), parse_type());
            if (!match(T_COMMA)) break;
        }
        consume(T_RBRACE, "맵 유형 끝에 '}'가 필요합니다");
        if (m->live == 0) error("맵 유형에는 키를 하나 이상 적어야 합니다 (아무 맵이나 받으려면 map)");
        t = MAP_V(m);
    } else if (match(T_STRING)) {
        Buf b = {0};
        int n = 1;
        buf_add(&b, P.prev.start + 1, P.prev.len - 2);
        while (match(T_PIPE)) {
            consume(T_STRING, "'|' 뒤에는 선택지 문자열이 필요합니다");
            buf_add(&b, "|", 1);
            buf_add(&b, P.prev.start + 1, P.prev.len - 2);
            n++;
        }
        if (n < 2) error("선택지 유형은 \"a\"|\"b\"처럼 둘 이상 적어야 합니다");
        t = STR_V(str_new(b.p ? b.p : "", b.len));
        free(b.p);
    } else if (match(T_IDENT) || match(T_FN)) {
        const char *s = P.prev.type == T_FN ? "fn" : P.prev.start;
        int n = P.prev.type == T_FN ? 2 : P.prev.len;
        if (!is_prim_type(s, n))
            error("알 수 없는 유형입니다 (int, number, string, bool, any, list, map, fn, [T], {키: T}, \"a\"|\"b\", T?)");
        t = STR_V(str_new(s, n));
    } else {
        error_cur("유형이 필요합니다");
        return STR_V(str_new("any", 3));
    }
    if (match(T_QUESTION)) {                     /* T? → T 또는 nil */
        List *l = list_new();
        list_push(l, NIL_V);
        list_push(l, t);
        t = LIST_V(l);
    }
    return t;
}

/* 스택 맨 위 값의 유형 검사. what은 오류 메시지 앞부분 ("변수 '나이'에는") */
static void emit_check_top(Value type, const char *what) {
    int k = make_const(type);
    int w = make_const(STR_V(str_new(what, (int)strlen(what))));
    op8(OP_CHECK, type_tag(type));
    emit16(k);
    emit16(w);
}
static void emit_check_local(int slot, Value type, const char *what) {
    int k = make_const(type);
    int w = make_const(STR_V(str_new(what, (int)strlen(what))));
    op8(OP_CHECK_LOCAL, slot);
    emit(type_tag(type));
    emit16(k);
    emit16(w);
}
static void emit_return_check(void) {
    if (C->ret_type.t == V_UNDEF) return;
    char w[200];
    snprintf(w, sizeof w, "함수 '%s'의 반환값으로는", C->fn->name);
    emit_check_top(C->ret_type, w);
}

/* ---------- 식(expression): Pratt 파서 ---------- */
typedef enum {
    PR_NONE, PR_ASSIGN, PR_OR, PR_AND, PR_EQ, PR_CMP,
    PR_TERM, PR_FACTOR, PR_UNARY, PR_CALL, PR_PRIMARY
} Prec;
typedef void (*ParseFn)(bool can_assign);
typedef struct { ParseFn prefix, infix; Prec prec; } Rule;

static Rule *rule(TType t);
static void parse_prec(Prec p);
static void expression(void) { parse_prec(PR_ASSIGN); }
static void declaration(void);

static bool is_compound(TType t) { return t == T_PLUSEQ || t == T_MINUSEQ || t == T_STAREQ || t == T_SLASHEQ; }
static TType compound_base(TType t) {
    return t == T_PLUSEQ ? T_PLUS : t == T_MINUSEQ ? T_MINUS : t == T_STAREQ ? T_STAR : T_SLASH;
}

/* 이항 연산 명령을 넣는다. 오른쪽이 숫자 상수 하나뿐이면 합친다 (예: n - 1 → SUB_K) */
static void emit_binop(TType opk, int rhs_start) {
    Chunk *c = chunk();
    if (C->last_op == rhs_start && c->count == rhs_start + 3 && last_instr() == OP_CONST) {
        int k = last_arg16(1);
        if (c->consts[k].t == V_NUM) {
            int f = -1;
            switch (opk) {
            case T_PLUS:    f = OP_ADD_K; break;
            case T_MINUS:   f = OP_SUB_K; break;
            case T_STAR:    f = OP_MUL_K; break;
            case T_SLASH:   f = OP_DIV_K; break;
            case T_PERCENT: f = OP_MOD_K; break;
            case T_LT:      f = OP_LT_K; break;
            case T_LE:      f = OP_LE_K; break;
            case T_GT:      f = OP_GT_K; break;
            case T_GE:      f = OP_GE_K; break;
            default: break;
            }
            if (f >= 0) { drop_last(); op16((uint8_t)f, k); return; }
        }
    }
    switch (opk) {
    case T_PLUS:    op(OP_ADD); break;
    case T_MINUS:   op(OP_SUB); break;
    case T_STAR:    op(OP_MUL); break;
    case T_SLASH:   op(OP_DIV); break;
    case T_PERCENT: op(OP_MOD); break;
    case T_EQEQ:    op(OP_EQ); break;
    case T_BANGEQ:  op(OP_NE); break;
    case T_LT:      op(OP_LT); break;
    case T_LE:      op(OP_LE); break;
    case T_GT:      op(OP_GT); break;
    case T_GE:      op(OP_GE); break;
    case T_IN:      op(OP_IN); break;
    default: break;
    }
}

static void number(bool ca) {
    (void)ca;
    char buf[64];
    int n = P.prev.len < 63 ? P.prev.len : 63;
    memcpy(buf, P.prev.start, n);
    buf[n] = '\0';
    emit_const(NUM_V(strtod(buf, NULL)));
}

static void string(bool ca) {
    (void)ca;
    const char *s = P.prev.start + 1;
    int n = P.prev.len - 2, j = 0;
    char *buf = xrealloc(NULL, n + 1);
    for (int i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) {
            char e = s[++i];
            buf[j++] = e == 'n' ? '\n' : e == 't' ? '\t' : e;
        } else {
            buf[j++] = s[i];
        }
    }
    emit_const(STR_V(str_new(buf, j)));
    free(buf);
}

static void literal(bool ca) {
    (void)ca;
    switch (P.prev.type) {
    case T_TRUE:  op(OP_TRUE); break;
    case T_FALSE: op(OP_FALSE); break;
    default:      op(OP_NIL); break;
    }
}

static void grouping(bool ca) { (void)ca; expression(); consume(T_RPAREN, "')'가 필요합니다"); }

static void unary(bool ca) {
    (void)ca;
    TType o = P.prev.type;
    if (o == T_NOT) {
        /* not은 비교보다 약하게 묶는다: not a == b → not (a == b) */
        parse_prec(PR_EQ);
        op(OP_NOT);
    } else {
        parse_prec(PR_UNARY);
        op(OP_NEG);
    }
}

static void binary(bool ca) {
    (void)ca;
    TType o = P.prev.type;
    int rhs = chunk()->count;
    parse_prec((Prec)(rule(o)->prec + 1));
    emit_binop(o, rhs);
}

/* and / or: 왼쪽 값만으로 결과가 정해지면 오른쪽을 건너뛴다 */
static void and_(bool ca) { (void)ca; int j = emit_jump(OP_AND); parse_prec(PR_AND); patch_jump(j); }
static void or_(bool ca)  { (void)ca; int j = emit_jump(OP_OR);  parse_prec(PR_OR);  patch_jump(j); }

static void variable(bool can_assign) {
    Token name = P.prev;
    int slot = resolve_local(&name);
    bool local = slot >= 0;
    if (!local) slot = global_slot(name.start, name.len);

    if (can_assign && match(T_EQ)) {
        expression();
    } else if (can_assign && is_compound(P.cur.type)) {
        TType o = compound_base(P.cur.type);
        advance();
        if (local) op8(OP_GET_LOCAL, slot); else op16(OP_GET_GLOBAL, slot);
        int rhs = chunk()->count;
        expression();
        emit_binop(o, rhs);
    } else {
        if (local) op8(OP_GET_LOCAL, slot); else op16(OP_GET_GLOBAL, slot);
        return;
    }
    Value ty = local ? C->locals[slot].type : gtypes[slot];
    if (ty.t != V_UNDEF) {
        char w[200];
        snprintf(w, sizeof w, "변수 '%.*s'에는", name.len, name.start);
        emit_check_top(ty, w);
    }
    if (local) op8(OP_SET_LOCAL, slot); else op16(OP_SET_GLOBAL, slot);
}

static void call(bool ca) {
    (void)ca;
    int argc = 0;
    if (!check(T_RPAREN)) {
        do {
            expression();
            if (++argc > 255) error("인자가 너무 많습니다");
        } while (match(T_COMMA));
    }
    consume(T_RPAREN, "인자 목록 뒤에 ')'가 필요합니다");
    op8(OP_CALL, argc);
}

/* 인덱스 꺼내기 / 넣기 / 복합 대입. 스택에는 [대상] [키]가 있다. */
static void finish_index(bool can_assign) {
    if (can_assign && match(T_EQ)) {
        expression();
        op(OP_INDEX_SET);
    } else if (can_assign && is_compound(P.cur.type)) {
        TType o = compound_base(P.cur.type);
        advance();
        op(OP_DUP2);
        op(OP_INDEX_GET);
        int rhs = chunk()->count;
        expression();
        emit_binop(o, rhs);
        op(OP_INDEX_SET);
    } else {
        op(OP_INDEX_GET);
    }
}

static void index_(bool can_assign) {
    expression();
    consume(T_RBRACKET, "인덱스 뒤에 ']'가 필요합니다");
    finish_index(can_assign);
}

/* m.이름 은 m["이름"] 과 같다 */
static void dot(bool can_assign) {
    consume(T_IDENT, "'.' 뒤에 이름이 필요합니다");
    emit_const(STR_V(str_new(P.prev.start, P.prev.len)));
    finish_index(can_assign);
}

static void list_lit(bool ca) {
    (void)ca;
    int n = 0;
    while (!check(T_RBRACKET) && !check(T_EOF)) {
        expression();
        n++;
        if (!match(T_COMMA)) break;
    }
    consume(T_RBRACKET, "리스트 끝에 ']'가 필요합니다");
    if (n > 0xffff) error("리스트 원소가 너무 많습니다");
    op16(OP_LIST, n);
}

/* {이름: 값, "문자열": 값, (식): 값} — 맨 이름은 문자열 키가 된다 */
static void map_lit(bool ca) {
    (void)ca;
    int n = 0;
    while (!check(T_RBRACE) && !check(T_EOF)) {
        if (check(T_IDENT)) {
            advance();
            emit_const(STR_V(str_new(P.prev.start, P.prev.len)));
        } else {
            expression();
        }
        consume(T_COLON, "맵의 키 뒤에 ':'가 필요합니다");
        expression();
        n++;
        if (!match(T_COMMA)) break;
    }
    consume(T_RBRACE, "맵 끝에 '}'가 필요합니다");
    if (n > 0xffff) error("맵 원소가 너무 많습니다");
    op16(OP_MAP, n);
}

/* by 뒤의 에이전트 이름을 읽어 그 에이전트를 부르는 내장 함수를 돌려준다 */
static NativeFn parse_agent(void) {
    static const struct { const char *name; NativeFn fn; } agents[] = {
        {"claude", n_claude}, {"codex", n_codex},
    };
    consume(T_IDENT, "by 뒤에는 에이전트 이름이 와야 합니다 (claude, codex)");
    for (size_t i = 0; i < sizeof agents / sizeof agents[0]; i++)
        if ((int)strlen(agents[i].name) == P.prev.len && memcmp(P.prev.start, agents[i].name, P.prev.len) == 0)
            return agents[i].fn;
    error("알 수 없는 에이전트입니다. by 뒤에는 claude나 codex를 쓸 수 있습니다");
    return n_claude;
}

/* by 블록(식):  by 에이전트 [(변수, ...)] [-> 유형] { 프롬프트 원문 } [with {옵션}]
 * 다음을 실행하는 코드를 만든다:
 *   에이전트(<원문> + to_json({변수: 값, ...}), <유형>, <옵션>)
 * { } 안은 Myna 코드가 아니라 에이전트에게 보낼 글이다. 적은 변수만 값이 함께 넘어간다. */
#define MAX_BLOCK_VARS 32
static void by_block(bool ca) {
    (void)ca;
    NativeFn agent = parse_agent();

    Token vars[MAX_BLOCK_VARS];
    int nvars = 0;
    if (match(T_LPAREN)) {
        if (!check(T_RPAREN)) {
            do {
                consume(T_IDENT, "by 블록의 괄호 안에는 변수 이름만 쓸 수 있습니다");
                if (nvars == MAX_BLOCK_VARS) { error("by 블록에 넘기는 변수가 너무 많습니다"); break; }
                vars[nvars++] = P.prev;
            } while (match(T_COMMA));
        }
        consume(T_RPAREN, "변수 목록 뒤에 ')'가 필요합니다");
    }
    Value ty = UNDEF_V;
    if (match(T_ARROW)) {
        ty = parse_type();
        Buf sb = {0};                          /* 에이전트가 돌려줄 수 있는 유형인지 미리 확인 */
        const char *e = type_schema(&sb, ty, 0);
        free(sb.p);
        if (e) error(e);
    }
    if (!check(T_LBRACE)) { error_cur("by 블록의 프롬프트는 '{'로 시작해야 합니다"); return; }

    /* 지금 렉서는 '{' 바로 뒤에 있다. 여기서부터는 토큰이 아니라 원문으로 읽는다 */
    Token open = P.cur;
    Buf raw = {0}, text = {0};
    if (!lex_raw_block(&raw)) {
        free(raw.p);
        error_at(&open, "by 블록을 닫는 '}'가 없습니다");
        P.cur = make(T_EOF);
        return;
    }
    Token close = make(T_RBRACE);
    advance();                                  /* '}' 다음 토큰을 읽어 온다 */
    P.prev = close;
    dedent(&raw, &text);
    free(raw.p);
    if (text.len == 0) error_at(&open, "by 블록의 프롬프트가 비어 있습니다");

    emit_const(NATIVE_V(agent));
    if (nvars > 0) buf_str(&text, "\n\n변수(JSON): ");
    emit_const(STR_V(str_new(text.p ? text.p : "", text.len)));
    free(text.p);
    if (nvars > 0) {
        emit_const(NATIVE_V(n_to_json));
        for (int i = 0; i < nvars; i++) {
            emit_const(STR_V(str_new(vars[i].start, vars[i].len)));
            int slot = resolve_local(&vars[i]);
            if (slot >= 0) op8(OP_GET_LOCAL, slot);
            else op16(OP_GET_GLOBAL, global_slot(vars[i].start, vars[i].len));
        }
        op16(OP_MAP, nvars);
        op8(OP_CALL, 1);
        op(OP_ADD);
    }
    if (ty.t != V_UNDEF) emit_const(ty); else op(OP_NIL);
    int argc = 2;
    /* 옵션: 닫는 '}'와 같은 줄의 with {…}. with는 예약어가 아니라 이 자리에서만 뜻을 가진다 */
    if (check(T_IDENT) && P.cur.len == 4 && memcmp(P.cur.start, "with", 4) == 0 && P.cur.line == close.line) {
        advance();
        consume(T_LBRACE, "with 뒤에는 옵션 맵 {…}이 와야 합니다");
        map_lit(false);
        argc = 3;
    }
    op8(OP_CALL, argc);
}

static Rule rules[] = {
    [T_LPAREN]   = {grouping, call,   PR_CALL},
    [T_LBRACKET] = {list_lit, index_, PR_CALL},
    [T_DOT]      = {NULL,     dot,    PR_CALL},
    [T_LBRACE]   = {map_lit,  NULL,   PR_NONE},
    [T_MINUS]    = {unary,    binary, PR_TERM},
    [T_PLUS]     = {NULL,     binary, PR_TERM},
    [T_STAR]     = {NULL,     binary, PR_FACTOR},
    [T_SLASH]    = {NULL,     binary, PR_FACTOR},
    [T_PERCENT]  = {NULL,     binary, PR_FACTOR},
    [T_EQEQ]     = {NULL,     binary, PR_EQ},
    [T_BANGEQ]   = {NULL,     binary, PR_EQ},
    [T_LT]       = {NULL,     binary, PR_CMP},
    [T_LE]       = {NULL,     binary, PR_CMP},
    [T_GT]       = {NULL,     binary, PR_CMP},
    [T_GE]       = {NULL,     binary, PR_CMP},
    [T_IN]       = {NULL,     binary, PR_CMP},
    [T_AND]      = {NULL,     and_,   PR_AND},
    [T_OR]       = {NULL,     or_,    PR_OR},
    [T_NOT]      = {unary,    NULL,   PR_NONE},
    [T_IDENT]    = {variable, NULL,   PR_NONE},
    [T_BY]       = {by_block, NULL,   PR_NONE},
    [T_STRING]   = {string,   NULL,   PR_NONE},
    [T_NUMBER]   = {number,   NULL,   PR_NONE},
    [T_TRUE]     = {literal,  NULL,   PR_NONE},
    [T_FALSE]    = {literal,  NULL,   PR_NONE},
    [T_NIL]      = {literal,  NULL,   PR_NONE},
    [T_EOF]      = {NULL,     NULL,   PR_NONE},
};
static Rule *rule(TType t) { return &rules[t]; }

static void parse_prec(Prec p) {
    advance();
    ParseFn prefix = rule(P.prev.type)->prefix;
    if (!prefix) { error("식이 필요합니다"); return; }
    bool can_assign = p <= PR_ASSIGN;
    prefix(can_assign);

    while (p <= rule(P.cur.type)->prec) {
        /* 세미콜론이 없으므로, 줄이 바뀐 뒤의 '(' 와 '[' 는 새 문장의 시작으로 본다 */
        if ((P.cur.type == T_LPAREN || P.cur.type == T_LBRACKET) && P.cur.line != P.prev.line) break;
        advance();
        rule(P.prev.type)->infix(can_assign);
    }
    if (can_assign && (match(T_EQ) || is_compound(P.cur.type))) error("대입할 수 없는 대상입니다");
}

/* ---------- 문장(statement) ---------- */
static void block(void) {
    while (!check(T_RBRACE) && !check(T_EOF)) declaration();
    consume(T_RBRACE, "블록 끝에 '}'가 필요합니다");
}
static void body(void) {
    consume(T_LBRACE, "'{'가 필요합니다");
    begin_scope();
    block();
    end_scope();
}

static void loop_begin(Loop *l) {
    l->outer = C->loop;
    l->depth = C->depth;
    l->nbreaks = l->nconts = 0;
    C->loop = l;
}
static void loop_continue_here(Loop *l) { for (int i = 0; i < l->nconts; i++) patch_jump(l->conts[i]); }
static void loop_end(Loop *l) {
    for (int i = 0; i < l->nbreaks; i++) patch_jump(l->breaks[i]);
    C->loop = l->outer;
}

static void break_stmt(bool is_break) {
    Loop *l = C->loop;
    if (!l) { error(is_break ? "반복문 밖에서는 break를 쓸 수 없습니다" : "반복문 밖에서는 continue를 쓸 수 없습니다"); return; }
    emit_pops_above(l->depth);       /* 반복문 안에서 만든 지역 변수를 내린다 */
    int j = emit_jump(OP_JUMP);
    if (is_break) {
        if (l->nbreaks == 128) { error("한 반복문 안의 break가 너무 많습니다"); return; }
        l->breaks[l->nbreaks++] = j;
    } else {
        if (l->nconts == 128) { error("한 반복문 안의 continue가 너무 많습니다"); return; }
        l->conts[l->nconts++] = j;
    }
}

static void if_stmt(void) {
    expression();
    int to_else = emit_cond_jump();
    body();
    if (match(T_ELSE)) {
        int to_end = emit_jump(OP_JUMP);
        patch_jump(to_else);
        if (match(T_IF)) if_stmt();
        else body();
        patch_jump(to_end);
    } else {
        patch_jump(to_else);
    }
}

static void while_stmt(void) {
    int start = mark_target();
    expression();
    int exit = emit_cond_jump();
    Loop l;
    loop_begin(&l);
    body();
    loop_continue_here(&l);
    emit_loop(start);
    patch_jump(exit);
    loop_end(&l);
}

/* for i in 시작..끝 { }   (끝은 포함하지 않음)
 * for x in 리스트/맵/문자열 { }   (맵은 키, 문자열은 글자 하나씩) */
static void for_stmt(void) {
    begin_scope();
    consume(T_IDENT, "반복 변수 이름이 필요합니다");
    Token var = P.prev;
    consume(T_IN, "'in'이 필요합니다");
    expression();
    Loop l;

    if (match(T_DOTDOT)) {
        expression();
        add_local(var);                          /* 시작값이 놓인 칸 = 반복 변수 */
        int slot = C->nlocals - 1;
        add_local(synthetic("(end)"));           /* 끝값이 놓인 숨은 칸 */
        op8(OP_FOR_PREP, slot);
        int exit = chunk()->count;
        emit16(0xffff);
        int body_start = mark_target();
        loop_begin(&l);
        body();
        loop_continue_here(&l);
        op8(OP_FOR_STEP, slot);
        emit16(chunk()->count - body_start + 2);
        patch_jump(exit);
    } else {
        /* 스택: [모음] [위치] [반복 변수] */
        add_local(synthetic("(seq)"));
        int seq = C->nlocals - 1;
        emit_const(NUM_V(0));
        add_local(synthetic("(i)"));
        op(OP_NIL);
        add_local(var);
        int start = mark_target();
        op8(OP_ITER, seq);
        int exit = chunk()->count;
        emit16(0xffff);
        loop_begin(&l);
        body();
        loop_continue_here(&l);
        emit_loop(start);
        patch_jump(exit);
    }
    loop_end(&l);
    end_scope();
}

static void return_stmt(void) {
    if (check(T_RBRACE) || check(T_EOF) || P.cur.line != P.prev.line) op(OP_NIL);
    else expression();
    emit_return_check();
    op(OP_RETURN);
}

static void print_stmt(void) {
    int n = 0;
    do { expression(); n++; } while (match(T_COMMA));
    if (n > 255) error("print 인자가 너무 많습니다");
    op8(OP_PRINT, n);
}

static void expr_stmt(void) {
    expression();
    /* 대입문이면 대입과 버리기를 합친다 */
    int last = last_instr();
    if (last == OP_SET_LOCAL) {
        int s = chunk()->code[C->last_op + 1];
        drop_last();
        op8(OP_SET_LOCAL_POP, s);
    } else if (last == OP_SET_GLOBAL) {
        int g = last_arg16(1);
        drop_last();
        op16(OP_SET_GLOBAL_POP, g);
    } else {
        op(OP_POP);
    }
}

static void statement(void) {
    if (match(T_PRINT))         print_stmt();
    else if (match(T_IF))       if_stmt();
    else if (match(T_WHILE))    while_stmt();
    else if (match(T_FOR))      for_stmt();
    else if (match(T_RETURN))   return_stmt();
    else if (match(T_BREAK))    break_stmt(true);
    else if (match(T_CONTINUE)) break_stmt(false);
    else if (match(T_LBRACE))   { begin_scope(); block(); end_scope(); }
    else                        expr_stmt();
}

static void let_decl(void) {
    consume(T_IDENT, "변수 이름이 필요합니다");
    Token name = P.prev;
    Value ty = UNDEF_V;
    if (match(T_COLON)) ty = parse_type();
    if (match(T_EQ)) expression(); else op(OP_NIL);
    if (ty.t != V_UNDEF) {
        char w[200];
        snprintf(w, sizeof w, "변수 '%.*s'에는", name.len, name.start);
        emit_check_top(ty, w);
    }
    if (C->depth > 0) {
        add_local_typed(name, ty);        /* 값이 이미 스택 꼭대기에 있으므로 그 칸이 곧 변수 */
    } else {
        int g = global_slot(name.start, name.len);
        gtypes[g] = ty;
        op16(OP_DEF_GLOBAL, g);
    }
}

/* fn 이름(매개변수: 유형) -> 유형 by 에이전트 ["설명"] [{옵션}]     (에이전트: claude, codex)
 * 본문 대신 다음을 실행하는 코드를 만든다:
 *   return 에이전트(<시그니처와 설명> + to_json({매개변수: 값, ...}), <반환 유형>, <옵션>)  */
static void by_agent(Token fname) {
    NativeFn agent = parse_agent();

    Buf b = {0};
    buf_str(&b, "다음 함수가 실제로 실행된 것처럼 그 반환값을 만들어 주세요. "
                "설명이나 다른 말은 덧붙이지 말고 반환값만 주세요.\n함수: ");
    buf_add(&b, fname.start, fname.len);
    buf_add(&b, "(", 1);
    for (int i = 1; i <= C->fn->arity; i++) {
        Local *l = &C->locals[i];
        if (i > 1) buf_add(&b, ", ", 2);
        buf_add(&b, l->name.start, l->name.len);
        if (l->type.t != V_UNDEF) { buf_add(&b, ": ", 2); type_to_str(&b, l->type); }
    }
    buf_add(&b, ")", 1);
    if (C->ret_type.t != V_UNDEF) {
        buf_add(&b, " -> ", 4);
        type_to_str(&b, C->ret_type);
        Buf sb = {0};                          /* 에이전트가 돌려줄 수 있는 유형인지 미리 확인 */
        const char *e = type_schema(&sb, C->ret_type, 0);
        free(sb.p);
        if (e) error(e);
    }
    if (check(T_STRING) && P.cur.line == P.prev.line) {      /* 설명 문자열 */
        advance();
        buf_str(&b, "\n설명: ");
        buf_add(&b, P.prev.start + 1, P.prev.len - 2);
    }
    buf_str(&b, "\n인자(JSON): ");

    emit_const(NATIVE_V(agent));
    emit_const(STR_V(str_new(b.p, b.len)));
    free(b.p);
    emit_const(NATIVE_V(n_to_json));
    for (int i = 1; i <= C->fn->arity; i++) {
        Local *l = &C->locals[i];
        emit_const(STR_V(str_new(l->name.start, l->name.len)));
        op8(OP_GET_LOCAL, i);
    }
    op16(OP_MAP, C->fn->arity);
    op8(OP_CALL, 1);
    op(OP_ADD);
    if (C->ret_type.t != V_UNDEF) emit_const(C->ret_type); else op(OP_NIL);
    int argc = 2;
    if (check(T_LBRACE) && P.cur.line == P.prev.line) {     /* 옵션 맵 */
        advance();
        map_lit(false);
        argc = 3;
    }
    op8(OP_CALL, argc);
    emit_return_check();
    op(OP_RETURN);
}

static void fn_decl(void) {
    if (C->enclosing || C->depth > 0) error("함수는 파일의 최상위에서만 선언할 수 있습니다");
    consume(T_IDENT, "함수 이름이 필요합니다");
    Token name = P.prev;
    int g = global_slot(name.start, name.len);

    Compiler c;
    compiler_init(&c, name.start, name.len);
    begin_scope();
    consume(T_LPAREN, "함수 이름 뒤에 '('가 필요합니다");
    if (!check(T_RPAREN)) {
        do {
            if (++C->fn->arity > 255) error_cur("매개변수가 너무 많습니다");
            consume(T_IDENT, "매개변수 이름이 필요합니다");
            Token pn = P.prev;
            Value pt = UNDEF_V;
            if (match(T_COLON)) pt = parse_type();
            add_local_typed(pn, pt);
        } while (match(T_COMMA));
    }
    consume(T_RPAREN, "매개변수 뒤에 ')'가 필요합니다");
    if (match(T_ARROW)) C->ret_type = parse_type();

    /* 유형을 적은 매개변수는 함수에 들어올 때 검사 */
    for (int i = 1; i <= C->fn->arity && i < C->nlocals; i++) {
        Local *l = &C->locals[i];
        if (l->type.t == V_UNDEF) continue;
        char w[200];
        snprintf(w, sizeof w, "함수 '%.*s'의 매개변수 '%.*s'에는", name.len, name.start, l->name.len, l->name.start);
        emit_check_local(i, l->type, w);
    }

    if (match(T_BY)) {
        by_agent(name);
    } else {
        consume(T_LBRACE, "함수 본문은 '{'로 시작해야 합니다 (또는 by claude, by codex)");
        block();
    }
    Fn *f = compiler_end();

    emit_const(FN_V(f));
    op16(OP_DEF_GLOBAL, g);
}

static void synchronize(void) {
    P.panic = false;
    while (!check(T_EOF)) {
        switch (P.cur.type) {
        case T_FN: case T_LET: case T_IF: case T_WHILE: case T_FOR:
        case T_RETURN: case T_PRINT: case T_BREAK: case T_CONTINUE:
            return;
        default:
            advance();
        }
    }
}

static void declaration(void) {
    if (match(T_FN))       fn_decl();
    else if (match(T_LET)) let_decl();
    else                   statement();
    if (P.panic) synchronize();
}

static Fn *compile(const char *src) {
    lex_init(src);
    C = NULL;
    Compiler c;
    compiler_init(&c, "<스크립트>", (int)strlen("<스크립트>"));
    P.had_error = P.panic = false;
    advance();
    while (!match(T_EOF)) declaration();
    Fn *f = compiler_end();
    return P.had_error ? NULL : f;
}

/* ---------- 역어셈블러 (-d 옵션) ---------- */
static void disassemble(Fn *f) {
    Chunk *c = &f->chunk;
    printf("== %s ==\n", f->name);
    for (int i = 0; i < c->count;) {
        uint8_t o = c->code[i];
        const uint8_t *a = &c->code[i + 1];
        printf("%04d  줄%-4d %-17s", i, c->lines[i], op_names[o] + 3);
        switch (op_fmt[o]) {
        case F_NONE:   i += 1; break;
        case F_U8:     printf("%5d", a[0]); i += 2; break;
        case F_COUNT:  printf("%5d", rd16(a)); i += 3; break;
        case F_CONST:  printf("%5d  ", rd16(a)); print_value(c->consts[rd16(a)]); i += 3; break;
        case F_GLOBAL: printf("%5d  %s", rd16(a), gnames[rd16(a)]); i += 3; break;
        case F_FWD:    printf("      → %04d", i + 3 + rd16(a)); i += 3; break;
        case F_BACK:   printf("      → %04d", i + 3 - rd16(a)); i += 3; break;
        case F_U8FWD:  printf("%5d → %04d", a[0], i + 4 + rd16(a + 1)); i += 4; break;
        case F_U8BACK: printf("%5d → %04d", a[0], i + 4 - rd16(a + 1)); i += 4; break;
        case F_KFWD:
            printf("%5d → %04d  ", rd16(a), i + 5 + rd16(a + 2));
            print_value(c->consts[rd16(a)]);
            i += 5;
            break;
        case F_CHECK: case F_CHECKL: {
            int off = op_fmt[o] == F_CHECKL ? 1 : 0;      /* [칸] 태그 유형 메시지 */
            if (off) printf("%5d  ", a[0]);
            Buf tb = {0};
            type_to_str(&tb, c->consts[rd16(a + off + 1)]);
            printf("%s", tb.p);
            free(tb.p);
            i += 6 + off;
            break;
        }
        }
        putchar('\n');
    }
    putchar('\n');
    for (int k = 0; k < c->nconsts; k++)
        if (c->consts[k].t == V_FN) disassemble(c->consts[k].as.f);
}

/* ============================================================
 * 6. 가상 머신(VM)
 * ============================================================ */
typedef struct { Fn *fn; uint8_t *ip; Value *slots; } Frame;

static Frame frames[FRAMES_MAX];
static int nframes;
static char nerr_msg[1024];      /* 내장 함수가 남긴 오류 메시지 */

static void runtime_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "실행 오류: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    /* 호출 경로가 길면 안쪽 10개와 바깥쪽 3개만 보여준다 */
    for (int i = nframes - 1, k = 0; i >= 0; i--, k++) {
        if (nframes > 13 && k == 10) fprintf(stderr, "  ... (호출 %d개 생략)\n", nframes - 13);
        if (nframes > 13 && k >= 10 && i >= 3) continue;
        Frame *f = &frames[i];
        int off = (int)(f->ip - f->fn->chunk.code) - 1;
        if (off < 0) off = 0;
        fprintf(stderr, "  [%d번째 줄] %s\n", f->fn->chunk.lines[off], f->fn->name);
    }
}

/* 리스트 인덱스 확인. 문제가 있으면 오류 메시지, 없으면 NULL. 음수는 뒤에서부터 센다. */
static const char *list_index(List *l, Value k, int *out) {
    static char msg[96];
    if (k.t != V_NUM || k.as.n != floor(k.as.n)) return "리스트 인덱스는 정수여야 합니다";
    double d = k.as.n;
    if (d < 0) d += l->count;
    if (d < 0 || d >= l->count) {
        snprintf(msg, sizeof msg, "리스트 범위를 벗어난 인덱스입니다: %.0f (길이 %d)", k.as.n, l->count);
        return msg;
    }
    *out = (int)d;
    return NULL;
}

static int utf8_len(uint8_t c) {
    return c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
}

/* 부분 문자열 찾기 (없으면 -1) */
static int str_find(const Str *s, const char *needle, int n, int from) {
    if (n == 0) return from;
    for (int i = from; i + n <= s->len; i++)
        if (memcmp(s->chars + i, needle, n) == 0) return i;
    return -1;
}

static void type_error(Value what, Value type, Value got) {
    Buf tb = {0}, vb = {0};
    type_to_str(&tb, type);
    buf_value(&vb, got, true, 0);
    runtime_error("유형 오류: %s %s만 들어갈 수 있습니다. 받은 값: %.80s (%s)",
                  what.as.s->chars, tb.p, vb.p ? vb.p : "", value_type_name(got));
    free(tb.p);
    free(vb.p);
}

static bool run(Fn *script) {
    Value *sp = stack;
    Value *G = gvals;
    *sp++ = FN_V(script);
    nframes = 1;
    Frame *fr = &frames[0];
    fr->fn = script;
    fr->ip = script->chunk.code;
    fr->slots = stack;

    uint8_t *ip = fr->ip;
    Value *slots = fr->slots;
    Value *K = script->chunk.consts;

#define READ8()  (*ip++)
#define READ16() (ip += 2, (uint16_t)((ip[-2] << 8) | ip[-1]))
#define PUSH(v)  (*sp++ = (v))
#define POP()    (*--sp)
#define TOP(n)   (sp[-1 - (n)])
#define SYNC()   (vm_sp = sp)            /* 객체를 만들기 전에 GC가 볼 스택 꼭대기를 맞춘다 */
#define LOAD()   (ip = fr->ip, slots = fr->slots, K = fr->fn->chunk.consts)
#define ERR(...) do { fr->ip = ip; runtime_error(__VA_ARGS__); return false; } while (0)
#define NEED_NUMS(msg) if (TOP(0).t != V_NUM || TOP(1).t != V_NUM) ERR(msg)
#define ARITH(op) do { NEED_NUMS("산술 연산에는 숫자가 필요합니다"); \
                       sp[-2].as.n = sp[-2].as.n op sp[-1].as.n; sp--; } while (0)
#define CMP(op)   do { NEED_NUMS("크기 비교에는 숫자가 필요합니다"); \
                       sp[-2] = BOOL_V(sp[-2].as.n op sp[-1].as.n); sp--; } while (0)
#define ARITH_K(op) do { double k = K[READ16()].as.n; \
                         if (TOP(0).t != V_NUM) ERR("산술 연산에는 숫자가 필요합니다"); \
                         sp[-1].as.n = sp[-1].as.n op k; } while (0)
#define CMP_K(op)   do { double k = K[READ16()].as.n; \
                         if (TOP(0).t != V_NUM) ERR("크기 비교에는 숫자가 필요합니다"); \
                         sp[-1] = BOOL_V(sp[-1].as.n op k); } while (0)
#define JCMP(op)    do { uint16_t d = READ16(); NEED_NUMS("크기 비교에는 숫자가 필요합니다"); \
                         bool r = sp[-2].as.n op sp[-1].as.n; sp -= 2; if (!r) ip += d; } while (0)
#define JCMP_K(op)  do { double k = K[READ16()].as.n; uint16_t d = READ16(); \
                         if (TOP(0).t != V_NUM) ERR("크기 비교에는 숫자가 필요합니다"); \
                         bool r = sp[-1].as.n op k; sp--; if (!r) ip += d; } while (0)

#if defined(__GNUC__) || defined(__clang__)
    /* computed goto: 명령어마다 분기표로 바로 점프 (CPU 분기 예측에 유리) */
#define X(o, f) &&L_##o,
    static void *dispatch[] = { OPCODES(X) };
#undef X
#define CASE(o) L_##o:
#define NEXT()  goto *dispatch[*ip++]
    NEXT();
#else
#define CASE(o) case o:
#define NEXT()  break
    for (;;) switch (*ip++) {
#endif

    CASE(OP_CONST)     PUSH(K[READ16()]); NEXT();
    CASE(OP_NIL)       PUSH(NIL_V); NEXT();
    CASE(OP_TRUE)      PUSH(BOOL_V(true)); NEXT();
    CASE(OP_FALSE)     PUSH(BOOL_V(false)); NEXT();
    CASE(OP_POP)       sp--; NEXT();
    CASE(OP_POPN)      sp -= READ8(); NEXT();
    CASE(OP_DUP2)      sp[0] = sp[-2]; sp[1] = sp[-1]; sp += 2; NEXT();
    CASE(OP_GET_LOCAL) PUSH(slots[READ8()]); NEXT();
    CASE(OP_SET_LOCAL) slots[READ8()] = TOP(0); NEXT();
    CASE(OP_SET_LOCAL_POP) slots[READ8()] = POP(); NEXT();

    CASE(OP_GET_GLOBAL) {
        uint16_t g = READ16();
        if (G[g].t == V_UNDEF) ERR("정의되지 않은 변수 '%s'", gnames[g]);
        PUSH(G[g]);
        NEXT();
    }
    CASE(OP_SET_GLOBAL) {
        uint16_t g = READ16();
        if (G[g].t == V_UNDEF) ERR("정의되지 않은 변수 '%s' (먼저 let으로 선언하세요)", gnames[g]);
        G[g] = TOP(0);
        NEXT();
    }
    CASE(OP_SET_GLOBAL_POP) {
        uint16_t g = READ16();
        if (G[g].t == V_UNDEF) ERR("정의되지 않은 변수 '%s' (먼저 let으로 선언하세요)", gnames[g]);
        G[g] = POP();
        NEXT();
    }
    CASE(OP_DEF_GLOBAL) { uint16_t g = READ16(); G[g] = POP(); NEXT(); }

    CASE(OP_ADD) {
        Value a = TOP(1), b = TOP(0);
        if (a.t == V_NUM && b.t == V_NUM) { sp[-2].as.n += b.as.n; sp--; }
        else if (a.t == V_STR || b.t == V_STR) {
            SYNC();
            Str *r = concat(a, b);
            sp--;
            sp[-1] = STR_V(r);
        }
        else ERR("'+'는 숫자끼리, 또는 문자열과 함께만 쓸 수 있습니다");
        NEXT();
    }
    CASE(OP_SUB) ARITH(-); NEXT();
    CASE(OP_MUL) ARITH(*); NEXT();
    CASE(OP_DIV) ARITH(/); NEXT();
    CASE(OP_MOD) {
        NEED_NUMS("산술 연산에는 숫자가 필요합니다");
        sp[-2].as.n = fmod(sp[-2].as.n, sp[-1].as.n);
        sp--;
        NEXT();
    }
    CASE(OP_NEG) {
        if (TOP(0).t != V_NUM) ERR("'-'에는 숫자가 필요합니다");
        sp[-1].as.n = -sp[-1].as.n;
        NEXT();
    }
    CASE(OP_NOT) sp[-1] = BOOL_V(sp[-1].t == V_NIL || (sp[-1].t == V_BOOL && !sp[-1].as.b)); NEXT();
    CASE(OP_EQ) { bool e = values_equal(TOP(1), TOP(0)); sp--; sp[-1] = BOOL_V(e); NEXT(); }
    CASE(OP_NE) { bool e = values_equal(TOP(1), TOP(0)); sp--; sp[-1] = BOOL_V(!e); NEXT(); }
    CASE(OP_LT) CMP(<);  NEXT();
    CASE(OP_LE) CMP(<=); NEXT();
    CASE(OP_GT) CMP(>);  NEXT();
    CASE(OP_GE) CMP(>=); NEXT();
    CASE(OP_IN) {
        Value x = TOP(1), c = TOP(0);
        bool r = false;
        if (c.t == V_LIST) {
            for (int i = 0; i < c.as.l->count && !r; i++) r = values_equal(c.as.l->items[i], x);
        } else if (c.t == V_MAP) {
            r = valid_key(x) && map_find(c.as.m, x, hash_value(x)) >= 0;
        } else if (c.t == V_STR) {
            if (x.t != V_STR) ERR("문자열 안에서는 문자열만 찾을 수 있습니다");
            r = str_find(c.as.s, x.as.s->chars, x.as.s->len, 0) >= 0;
        } else {
            ERR("'in' 오른쪽에는 리스트, 맵, 문자열이 와야 합니다");
        }
        sp--;
        sp[-1] = BOOL_V(r);
        NEXT();
    }

    /* 상수와 합친 연산 (컴파일러는 숫자 상수일 때만 만든다) */
    CASE(OP_ADD_K) {
        Value k = K[READ16()];
        if (TOP(0).t == V_NUM) sp[-1].as.n += k.as.n;
        else if (TOP(0).t == V_STR) { SYNC(); Str *r = concat(TOP(0), k); sp[-1] = STR_V(r); }
        else ERR("'+'는 숫자끼리, 또는 문자열과 함께만 쓸 수 있습니다");
        NEXT();
    }
    CASE(OP_SUB_K) ARITH_K(-); NEXT();
    CASE(OP_MUL_K) ARITH_K(*); NEXT();
    CASE(OP_DIV_K) ARITH_K(/); NEXT();
    CASE(OP_MOD_K) {
        double k = K[READ16()].as.n;
        if (TOP(0).t != V_NUM) ERR("산술 연산에는 숫자가 필요합니다");
        sp[-1].as.n = fmod(sp[-1].as.n, k);
        NEXT();
    }
    CASE(OP_LT_K) CMP_K(<);  NEXT();
    CASE(OP_LE_K) CMP_K(<=); NEXT();
    CASE(OP_GT_K) CMP_K(>);  NEXT();
    CASE(OP_GE_K) CMP_K(>=); NEXT();

    CASE(OP_JUMP)          { uint16_t d = READ16(); ip += d; NEXT(); }
    CASE(OP_JUMP_IF_FALSE) {
        uint16_t d = READ16();
        Value v = POP();
        if (v.t == V_NIL || (v.t == V_BOOL && !v.as.b)) ip += d;
        NEXT();
    }
    CASE(OP_AND) {
        uint16_t d = READ16();
        if (TOP(0).t == V_NIL || (TOP(0).t == V_BOOL && !TOP(0).as.b)) ip += d; else sp--;
        NEXT();
    }
    CASE(OP_OR) {
        uint16_t d = READ16();
        if (TOP(0).t == V_NIL || (TOP(0).t == V_BOOL && !TOP(0).as.b)) sp--; else ip += d;
        NEXT();
    }
    CASE(OP_LOOP) { uint16_t d = READ16(); ip -= d; NEXT(); }

    /* 비교와 점프를 합친 명령 */
    CASE(OP_JLT) JCMP(<);  NEXT();
    CASE(OP_JLE) JCMP(<=); NEXT();
    CASE(OP_JGT) JCMP(>);  NEXT();
    CASE(OP_JGE) JCMP(>=); NEXT();
    CASE(OP_JLT_K) JCMP_K(<);  NEXT();
    CASE(OP_JLE_K) JCMP_K(<=); NEXT();
    CASE(OP_JGT_K) JCMP_K(>);  NEXT();
    CASE(OP_JGE_K) JCMP_K(>=); NEXT();

    CASE(OP_FOR_PREP) {
        uint8_t s = READ8();
        uint16_t d = READ16();
        Value *v = &slots[s];
        if (v[0].t != V_NUM || v[1].t != V_NUM) ERR("for 범위에는 숫자가 필요합니다");
        if (!(v[0].as.n < v[1].as.n)) ip += d;
        NEXT();
    }
    CASE(OP_FOR_STEP) {
        uint8_t s = READ8();
        uint16_t d = READ16();
        Value *v = &slots[s];
        if (v[0].t != V_NUM) ERR("반복 변수에 숫자가 아닌 값이 들어갔습니다");
        v[0].as.n += 1;
        if (v[0].as.n < v[1].as.n) ip -= d;
        NEXT();
    }
    /* for x in 모음: 칸 [모음] [위치] [반복 변수] */
    CASE(OP_ITER) {
        uint8_t s = READ8();
        uint16_t d = READ16();
        Value *v = &slots[s];
        int i = (int)v[1].as.n;
        switch (v[0].t) {
        case V_LIST:
            if (i < v[0].as.l->count) { v[2] = v[0].as.l->items[i]; v[1].as.n = i + 1; }
            else ip += d;
            break;
        case V_MAP: {
            Map *m = v[0].as.m;
            while (i < m->count && m->entries[i].key.t == V_UNDEF) i++;
            if (i < m->count) { v[2] = m->entries[i].key; v[1].as.n = i + 1; }
            else ip += d;
            break;
        }
        case V_STR: {
            Str *str = v[0].as.s;
            if (i < str->len) {
                int n = utf8_len((uint8_t)str->chars[i]);
                if (i + n > str->len) n = str->len - i;
                SYNC();
                Str *ch = str_new(str->chars + i, n);
                v[2] = STR_V(ch);
                v[1].as.n = i + n;
            } else {
                ip += d;
            }
            break;
        }
        default:
            ERR("for ... in 에는 리스트, 맵, 문자열이나 범위(a..b)만 쓸 수 있습니다");
        }
        NEXT();
    }

    CASE(OP_LIST) {
        int n = READ16();
        SYNC();
        List *l = list_new();
        list_reserve(l, n);
        if (n > 0) memcpy(l->items, sp - n, sizeof(Value) * n);
        l->count = n;
        sp -= n;
        PUSH(LIST_V(l));
        NEXT();
    }
    CASE(OP_MAP) {
        int n = READ16();
        SYNC();
        Map *m = map_new();
        Value *base = sp - 2 * n;
        for (int i = 0; i < n; i++) {
            if (!valid_key(base[2 * i])) ERR("맵의 키는 문자열, 숫자, 불리언만 쓸 수 있습니다");
            map_set(m, base[2 * i], base[2 * i + 1]);
        }
        sp = base;
        PUSH(MAP_V(m));
        NEXT();
    }
    CASE(OP_INDEX_GET) {
        Value o = TOP(1), k = TOP(0), r = NIL_V;
        if (o.t == V_LIST) {
            int i;
            const char *e = list_index(o.as.l, k, &i);
            if (e) ERR("%s", e);
            r = o.as.l->items[i];
        } else if (o.t == V_MAP) {
            if (!valid_key(k)) ERR("맵의 키는 문자열, 숫자, 불리언만 쓸 수 있습니다");
            map_get(o.as.m, k, &r);                 /* 없는 키는 nil */
        } else if (o.t == V_STR) {
            ERR("문자열은 인덱스로 꺼낼 수 없습니다 (for 글자 in 문자열 을 쓰세요)");
        } else {
            ERR("인덱스를 쓸 수 없는 값입니다");
        }
        sp--;
        sp[-1] = r;
        NEXT();
    }
    CASE(OP_INDEX_SET) {
        Value o = TOP(2), k = TOP(1), v = TOP(0);
        if (o.t == V_LIST) {
            int i;
            const char *e = list_index(o.as.l, k, &i);
            if (e) ERR("%s", e);
            o.as.l->items[i] = v;
        } else if (o.t == V_MAP) {
            if (!valid_key(k)) ERR("맵의 키는 문자열, 숫자, 불리언만 쓸 수 있습니다");
            map_set(o.as.m, k, v);
        } else {
            ERR("이 값에는 인덱스로 넣을 수 없습니다");
        }
        sp -= 2;
        sp[-1] = v;
        NEXT();
    }

    CASE(OP_CALL) {
        int argc = READ8();
        Value callee = sp[-1 - argc];
        if (callee.t == V_FN) {
            Fn *f = callee.as.f;
            if (argc != f->arity)
                ERR("%s(): 인자 %d개가 필요한데 %d개를 받았습니다", f->name, f->arity, argc);
            if (nframes == FRAMES_MAX || sp + FRAME_ROOM > stack + STACK_MAX)
                ERR("호출이 너무 깊습니다 (스택 오버플로)");
            fr->ip = ip;
            fr = &frames[nframes++];
            fr->fn = f;
            fr->ip = f->chunk.code;
            fr->slots = sp - argc - 1;
            LOAD();
        } else if (callee.t == V_NATIVE) {
            Value r = NIL_V;
            SYNC();
            if (!callee.as.nat(argc, sp - argc, &r)) ERR("%s", nerr_msg);
            sp -= argc + 1;
            PUSH(r);
        } else {
            ERR("함수가 아닌 값은 호출할 수 없습니다");
        }
        NEXT();
    }
    CASE(OP_RETURN) {
        Value r = POP();
        if (--nframes == 0) return true;
        sp = fr->slots;
        PUSH(r);
        fr = &frames[nframes - 1];
        LOAD();
        NEXT();
    }
    /* 유형 검사: [태그] [유형 상수] [메시지 상수] */
    CASE(OP_CHECK) {
        uint8_t tag = READ8();
        uint16_t k = READ16(), w = READ16();
        if (!fast_type_check(tag, TOP(0), K[k])) { fr->ip = ip; type_error(K[w], K[k], TOP(0)); return false; }
        NEXT();
    }
    CASE(OP_CHECK_LOCAL) {
        uint8_t s = READ8(), tag = READ8();
        uint16_t k = READ16(), w = READ16();
        if (!fast_type_check(tag, slots[s], K[k])) { fr->ip = ip; type_error(K[w], K[k], slots[s]); return false; }
        NEXT();
    }
    CASE(OP_PRINT) {
        int n = READ8();
        for (int i = n; i > 0; i--) {
            print_value(sp[-i]);
            if (i > 1) putchar(' ');
        }
        putchar('\n');
        sp -= n;
        NEXT();
    }

#if !(defined(__GNUC__) || defined(__clang__))
    }
#endif
    return true;
}

/* ============================================================
 * 7. 내장 함수
 * ============================================================ */
static bool nerr(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(nerr_msg, sizeof nerr_msg, fmt, ap);
    va_end(ap);
    return false;
}
#define NEED_ARGS(name, n) \
    do { if (argc != (n)) return nerr("%s(): 인자 %d개가 필요한데 %d개를 받았습니다", name, n, argc); } while (0)

static bool n_clock(int argc, Value *a, Value *out) {
    (void)a;
    NEED_ARGS("clock", 0);
    *out = NUM_V((double)clock() / CLOCKS_PER_SEC);
    return true;
}
static bool n_sqrt(int argc, Value *a, Value *out) {
    NEED_ARGS("sqrt", 1);
    if (a[0].t != V_NUM) return nerr("sqrt(): 숫자가 필요합니다");
    *out = NUM_V(sqrt(a[0].as.n));
    return true;
}
static bool n_floor(int argc, Value *a, Value *out) {
    NEED_ARGS("floor", 1);
    if (a[0].t != V_NUM) return nerr("floor(): 숫자가 필요합니다");
    *out = NUM_V(floor(a[0].as.n));
    return true;
}
/* 문자열은 바이트가 아니라 글자 수를 센다 ("한글" → 2) */
static bool n_len(int argc, Value *a, Value *out) {
    NEED_ARGS("len", 1);
    switch (a[0].t) {
    case V_STR: {
        int n = 0;
        for (int i = 0; i < a[0].as.s->len; i++)
            if (((uint8_t)a[0].as.s->chars[i] & 0xC0) != 0x80) n++;
        *out = NUM_V(n);
        return true;
    }
    case V_LIST: *out = NUM_V(a[0].as.l->count); return true;
    case V_MAP:  *out = NUM_V(a[0].as.m->live); return true;
    default:     return nerr("len(): 문자열, 리스트, 맵만 받을 수 있습니다");
    }
}
static bool n_push(int argc, Value *a, Value *out) {
    NEED_ARGS("push", 2);
    if (a[0].t != V_LIST) return nerr("push(): 첫 인자는 리스트여야 합니다");
    list_push(a[0].as.l, a[1]);
    *out = NIL_V;
    return true;
}
static bool n_pop(int argc, Value *a, Value *out) {
    NEED_ARGS("pop", 1);
    if (a[0].t != V_LIST) return nerr("pop(): 리스트가 필요합니다");
    if (a[0].as.l->count == 0) return nerr("pop(): 빈 리스트입니다");
    *out = a[0].as.l->items[--a[0].as.l->count];
    return true;
}
/* remove(리스트, 인덱스) → 꺼낸 값,  remove(맵, 키) → 지웠으면 true */
static bool n_remove(int argc, Value *a, Value *out) {
    NEED_ARGS("remove", 2);
    if (a[0].t == V_LIST) {
        List *l = a[0].as.l;
        int i;
        const char *e = list_index(l, a[1], &i);
        if (e) return nerr("remove(): %s", e);
        *out = l->items[i];
        memmove(&l->items[i], &l->items[i + 1], sizeof(Value) * (l->count - i - 1));
        l->count--;
        return true;
    }
    if (a[0].t == V_MAP) {
        *out = BOOL_V(valid_key(a[1]) && map_remove(a[0].as.m, a[1]));
        return true;
    }
    return nerr("remove(): 리스트나 맵이 필요합니다");
}
static bool map_list(int argc, Value *a, Value *out, bool want_keys) {
    NEED_ARGS(want_keys ? "keys" : "values", 1);
    if (a[0].t != V_MAP) return nerr("%s(): 맵이 필요합니다", want_keys ? "keys" : "values");
    List *l = list_new();              /* a[0]은 스택에 있으므로 GC로부터 안전 */
    Map *m = a[0].as.m;
    list_reserve(l, m->live);
    for (int i = 0; i < m->count; i++)
        if (m->entries[i].key.t != V_UNDEF) list_push(l, want_keys ? m->entries[i].key : m->entries[i].val);
    *out = LIST_V(l);
    return true;
}
static bool n_keys(int argc, Value *a, Value *out) { return map_list(argc, a, out, true); }
static bool n_values(int argc, Value *a, Value *out) { return map_list(argc, a, out, false); }

static bool n_str(int argc, Value *a, Value *out) {
    NEED_ARGS("str", 1);
    if (a[0].t == V_STR) { *out = a[0]; return true; }
    Buf b = {0};
    buf_value(&b, a[0], false, 0);
    *out = STR_V(str_new(b.p ? b.p : "", b.len));
    free(b.p);
    return true;
}
/* 문자열을 숫자로. 숫자가 아니면 nil */
static bool n_num(int argc, Value *a, Value *out) {
    NEED_ARGS("num", 1);
    if (a[0].t == V_NUM) { *out = a[0]; return true; }
    *out = NIL_V;
    if (a[0].t != V_STR) return true;
    const char *s = a[0].as.s->chars;
    char *end;
    double d = strtod(s, &end);
    if (end == s) return true;
    while (isspace((unsigned char)*end)) end++;
    if (*end == '\0') *out = NUM_V(d);
    return true;
}
static bool n_type(int argc, Value *a, Value *out) {
    NEED_ARGS("type", 1);
    const char *n = value_type_name(a[0]);
    *out = STR_V(str_new(n, (int)strlen(n)));
    return true;
}
static bool n_join(int argc, Value *a, Value *out) {
    NEED_ARGS("join", 2);
    if (a[0].t != V_LIST || a[1].t != V_STR) return nerr("join(): join(리스트, 구분자) 형태로 써야 합니다");
    Buf b = {0};
    for (int i = 0; i < a[0].as.l->count; i++) {
        if (i) buf_add(&b, a[1].as.s->chars, a[1].as.s->len);
        buf_value(&b, a[0].as.l->items[i], false, 0);
    }
    *out = STR_V(str_new(b.p ? b.p : "", b.len));
    free(b.p);
    return true;
}
/* split(문자열, 구분자). 구분자가 ""이면 글자 하나씩 나눈다 */
static bool n_split(int argc, Value *a, Value *out) {
    NEED_ARGS("split", 2);
    if (a[0].t != V_STR || a[1].t != V_STR) return nerr("split(): split(문자열, 구분자) 형태로 써야 합니다");
    Str *s = a[0].as.s, *sep = a[1].as.s;
    List *l = list_new();
    tmp_push(LIST_V(l));               /* 조각 문자열을 만드는 동안 리스트를 GC로부터 보호 */
    if (sep->len == 0) {
        for (int i = 0; i < s->len;) {
            int n = utf8_len((uint8_t)s->chars[i]);
            if (i + n > s->len) n = s->len - i;
            Str *piece = str_new(s->chars + i, n);
            list_push(l, STR_V(piece));
            i += n;
        }
    } else {
        int from = 0;
        for (;;) {
            int at = str_find(s, sep->chars, sep->len, from);
            int end = at < 0 ? s->len : at;
            Str *piece = str_new(s->chars + from, end - from);
            list_push(l, STR_V(piece));
            if (at < 0) break;
            from = at + sep->len;
        }
    }
    tmp_pop();
    *out = LIST_V(l);
    return true;
}
/* input() 또는 input(안내문): 한 줄 읽기. 입력이 끝나면 nil */
static bool n_input(int argc, Value *a, Value *out) {
    if (argc > 1) return nerr("input(): 인자는 0개나 1개여야 합니다");
    if (argc == 1) { print_value(a[0]); fflush(stdout); }
    Buf b = {0};
    int c;
    bool any = false;
    while ((c = getchar()) != EOF) {
        any = true;
        if (c == '\n') break;
        char ch = (char)c;
        buf_add(&b, &ch, 1);
    }
    if (!any) { *out = NIL_V; free(b.p); return true; }
    if (b.len && b.p[b.len - 1] == '\r') b.len--;
    *out = STR_V(str_new(b.p ? b.p : "", b.len));
    free(b.p);
    return true;
}


static bool n_to_json(int argc, Value *a, Value *out) {
    NEED_ARGS("to_json", 1);
    Buf b = {0};
    const char *e = buf_json(&b, a[0], 0);
    if (e) { free(b.p); return nerr("to_json(): %s", e); }
    *out = STR_V(str_new(b.p, b.len));
    free(b.p);
    return true;
}
static bool n_from_json(int argc, Value *a, Value *out) {
    NEED_ARGS("from_json", 1);
    if (a[0].t != V_STR) return nerr("from_json(): 문자열이 필요합니다");
    const char *e;
    if (!json_decode(a[0].as.s->chars, a[0].as.s->len, out, &e)) return nerr("from_json(): %s", e);
    return true;
}

/* ---------- Claude Code 연동 ----------
 * claude(프롬프트)                 → 답을 문자열로
 * claude(프롬프트, 유형)           → 유형에 맞는 Myna 값으로
 * claude(프롬프트, 유형, 옵션)
 *
 * 유형:  "string" "number" "int" "bool"
 *        "긍정|부정|중립"          (셋 중 하나인 문자열)
 *        ["string"]               (문자열 리스트)
 *        {이름: "string", 나이: "int"}   (이 키들을 가진 맵)
 * 옵션:  model, system, tools(리스트), dir, input, permission, bare
 *
 * 내부에서는 claude -p --output-format json --json-schema ... 를 실행한다.
 * 셸을 거치지 않으므로 프롬프트에 어떤 글자가 있어도 안전하다.
 * 실행 파일은 환경 변수 MYNA_CLAUDE로 바꿀 수 있다 (기본: claude). */

/* 객체를 만들지 않고 문자열 키로 맵 찾기 */
static bool map_get_cstr(Map *m, const char *key, Value *out) {
    int n = (int)strlen(key);
    for (int i = 0; i < m->count; i++) {
        Value k = m->entries[i].key;
        if (k.t == V_STR && k.as.s->len == n && memcmp(k.as.s->chars, key, n) == 0) {
            *out = m->entries[i].val;
            return true;
        }
    }
    return false;
}

typedef struct { char **v; int n, cap; } Args;
static void args_add(Args *a, const char *s) {
    if (a->n + 2 > a->cap) {
        a->cap = a->cap < 16 ? 16 : a->cap * 2;
        a->v = xrealloc(a->v, a->cap * sizeof(char *));
    }
    a->v[a->n++] = (char *)s;
    a->v[a->n] = NULL;
}

static void read_all(int fd, Buf *b) {
    char tmp[8192];
    for (;;) {
        ssize_t r = read(fd, tmp, sizeof tmp);
        if (r > 0) buf_add(b, tmp, (int)r);
        else if (r < 0 && errno == EINTR) continue;
        else break;
    }
}

/* 셸 없이 프로그램을 실행하고 표준 출력/오류를 모은다. 실패하면 오류 메시지 */
static const char *spawn_capture(char **argv, const char *dir, const char *in, int inlen,
                                 Buf *out, Buf *errb, int *status) {
    char inpath[] = "/tmp/myna-in-XXXXXX", errpath[] = "/tmp/myna-err-XXXXXX";
    int infd = -1, errfd, pfd[2];
    if (in) {                                   /* 표준 입력으로 넘길 내용은 임시 파일로 (막힘 방지) */
        infd = mkstemp(inpath);
        if (infd < 0) return "임시 파일을 만들 수 없습니다";
        unlink(inpath);
        for (int done = 0; done < inlen;) {
            ssize_t w = write(infd, in + done, inlen - done);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { close(infd); return "임시 파일에 쓸 수 없습니다"; }
            done += (int)w;
        }
        lseek(infd, 0, SEEK_SET);
    }
    errfd = mkstemp(errpath);
    if (errfd < 0) { if (infd >= 0) close(infd); return "임시 파일을 만들 수 없습니다"; }
    unlink(errpath);
    if (pipe(pfd) != 0) { close(errfd); if (infd >= 0) close(infd); return "파이프를 만들 수 없습니다"; }

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]); close(pfd[1]); close(errfd);
        if (infd >= 0) close(infd);
        return "프로세스를 만들 수 없습니다";
    }
    if (pid == 0) {                             /* 자식 */
        int fd0 = infd >= 0 ? infd : open("/dev/null", O_RDONLY);
        if (fd0 >= 0) dup2(fd0, 0);
        dup2(pfd[1], 1);
        dup2(errfd, 2);
        close(pfd[0]);
        close(pfd[1]);
        if (dir && chdir(dir) != 0) {
            fprintf(stderr, "작업 폴더로 이동할 수 없습니다: %s\n", dir);
            _exit(126);
        }
        execvp(argv[0], argv);
        fprintf(stderr, "실행할 수 없습니다: %s (%s)\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(pfd[1]);
    read_all(pfd[0], out);
    close(pfd[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    *status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
    lseek(errfd, 0, SEEK_SET);
    read_all(errfd, errb);
    close(errfd);
    if (infd >= 0) close(infd);
    return NULL;
}

static bool n_claude(int argc, Value *a, Value *out) {
    if (argc < 1 || argc > 3) return nerr("claude(): claude(프롬프트, [유형], [옵션]) 형태로 써야 합니다");
    if (a[0].t != V_STR) return nerr("claude(): 프롬프트는 문자열이어야 합니다");
    if (a[0].as.s->len > 100000) return nerr("claude(): 프롬프트가 너무 깁니다. 긴 내용은 옵션 input으로 넘기세요");
    Value spec = argc >= 2 ? a[1] : NIL_V;
    bool text_mode = spec.t == V_NIL || (spec.t == V_STR && strcmp(spec.as.s->chars, "string") == 0);
    Map *opt = NULL;
    if (argc == 3) {
        if (a[2].t != V_MAP) return nerr("claude(): 옵션은 맵이어야 합니다 (예: {model: \"sonnet\"})");
        opt = a[2].as.m;
    }

    bool ok = false;
    Buf schema = {0}, tools = {0}, so = {0}, se = {0};
    Args args = {0};
    char *exe_abs = NULL;
    const char *dir = NULL, *input = NULL;
    int input_len = 0;

    /* 결과 유형은 {"value": 유형} 객체로 감싸서 넘긴다 (최상위는 객체여야 하므로) */
    if (!text_mode) {
        buf_str(&schema, "{\"type\":\"object\",\"properties\":{\"value\":");
        const char *e = type_schema(&schema, spec, 0);
        if (e) { nerr("claude(): %s", e); goto done; }
        buf_str(&schema, "},\"required\":[\"value\"],\"additionalProperties\":false}");
    }

    const char *exe = getenv("MYNA_CLAUDE");
    if (!exe || !*exe) exe = "claude";
    /* 상대 경로(./x, dir/x)는 작업 폴더를 옮기기 전에 절대 경로로 바꿔 둔다 */
    if (strchr(exe, '/') && exe[0] != '/') {
        exe_abs = realpath(exe, NULL);
        if (exe_abs) exe = exe_abs;
    }
    args_add(&args, exe);
    args_add(&args, "-p");
    args_add(&args, "--output-format");
    args_add(&args, "json");
    args_add(&args, "--no-session-persistence");
    if (!text_mode) { args_add(&args, "--json-schema"); args_add(&args, schema.p); }

    if (opt) {
        for (int i = 0; i < opt->count; i++) {
            Entry *en = &opt->entries[i];
            if (en->key.t == V_UNDEF) continue;
            if (en->key.t != V_STR) { nerr("claude(): 옵션 이름은 문자열이어야 합니다"); goto done; }
            const char *k = en->key.as.s->chars;
            Value v = en->val;
            if (strcmp(k, "bare") == 0) {
                if (v.t != V_BOOL) { nerr("claude(): 옵션 bare는 true/false여야 합니다"); goto done; }
                if (v.as.b) args_add(&args, "--bare");
                continue;
            }
            if (strcmp(k, "tools") == 0) {
                if (v.t != V_LIST) { nerr("claude(): 옵션 tools는 [\"Read\", \"Grep\"] 같은 리스트여야 합니다"); goto done; }
                for (int t = 0; t < v.as.l->count; t++) {
                    Value tv = v.as.l->items[t];
                    if (tv.t != V_STR) { nerr("claude(): tools 안에는 도구 이름 문자열만 넣을 수 있습니다"); goto done; }
                    if (t) buf_add(&tools, ",", 1);
                    buf_add(&tools, tv.as.s->chars, tv.as.s->len);
                }
                if (tools.len) { args_add(&args, "--allowedTools"); args_add(&args, tools.p); }
                continue;
            }
            if (v.t != V_STR) { nerr("claude(): 옵션 %s는 문자열이어야 합니다", k); goto done; }
            const char *sv = v.as.s->chars;
            if (strcmp(k, "model") == 0)           { args_add(&args, "--model"); args_add(&args, sv); }
            else if (strcmp(k, "system") == 0)     { args_add(&args, "--append-system-prompt"); args_add(&args, sv); }
            else if (strcmp(k, "permission") == 0) { args_add(&args, "--permission-mode"); args_add(&args, sv); }
            else if (strcmp(k, "dir") == 0)        dir = sv;
            else if (strcmp(k, "input") == 0)      { input = sv; input_len = v.as.s->len; }
            else {
                nerr("claude(): 알 수 없는 옵션 '%s' (model, system, tools, dir, input, permission, bare)", k);
                goto done;
            }
        }
    }
    args_add(&args, "--");                      /* 프롬프트가 '-'로 시작해도 옵션으로 오인하지 않게 */
    args_add(&args, a[0].as.s->chars);

    int status = 0;
    const char *e = spawn_capture(args.v, dir, input, input_len, &so, &se, &status);
    if (e) { nerr("claude(): %s", e); goto done; }

    Value res;
    const char *je;
    if (so.len == 0 || !json_decode(so.p, so.len, &res, &je)) {
        while (se.len && (se.p[se.len - 1] == '\n' || se.p[se.len - 1] == '\r')) se.p[--se.len] = '\0';
        while (so.len && (so.p[so.len - 1] == '\n' || so.p[so.len - 1] == '\r')) so.p[--so.len] = '\0';
        if (status == 127 || status == 126)
            nerr("claude(): %.300s — Claude Code 설치 여부나 MYNA_CLAUDE 환경 변수를 확인하세요",
                 se.len ? se.p : exe);
        else
            nerr("claude(): Claude Code가 알 수 없는 출력을 냈습니다 (종료 코드 %d): %.300s",
                 status, se.len ? se.p : (so.p ? so.p : ""));
        goto done;
    }
    if (res.t != V_MAP) { nerr("claude(): Claude Code의 출력 형식이 예상과 다릅니다"); goto done; }
    tmp_push(res);                              /* 아래에서 객체를 만들 수 있으므로 보호 */

    Value is_err = NIL_V, result = NIL_V, structured;
    map_get_cstr(res.as.m, "is_error", &is_err);
    map_get_cstr(res.as.m, "result", &result);
    if ((is_err.t == V_BOOL && is_err.as.b) || status != 0) {
        nerr("claude(): Claude Code 오류: %.600s",
             result.t == V_STR ? result.as.s->chars : (se.len ? se.p : "알 수 없는 오류"));
        tmp_pop();
        goto done;
    }
    if (text_mode) {
        if (result.t != V_STR) { nerr("claude(): 답이 비어 있습니다"); tmp_pop(); goto done; }
        *out = result;
    } else {
        Value v;
        if (!map_get_cstr(res.as.m, "structured_output", &structured) || structured.t != V_MAP ||
            !map_get_cstr(structured.as.m, "value", &v)) {
            nerr("claude(): Claude가 지정한 형식으로 답하지 않았습니다. 받은 답: %.400s",
                 result.t == V_STR ? result.as.s->chars : "(없음)");
            tmp_pop();
            goto done;
        }
        if (!type_matches(v, spec)) {
            Buf jb = {0};
            buf_json(&jb, v, 0);
            nerr("claude(): 받은 결과가 지정한 유형과 맞지 않습니다: %.400s", jb.p ? jb.p : "");
            free(jb.p);
            tmp_pop();
            goto done;
        }
        *out = v;
    }
    tmp_pop();
    ok = true;

done:
    free(schema.p);
    free(tools.p);
    free(so.p);
    free(se.p);
    free(args.v);
    free(exe_abs);
    return ok;
}

/* ---------- Codex CLI 연동 ----------
 * codex(프롬프트, [유형], [옵션])     유형 쓰는 법은 claude()와 같다
 * 옵션:  model, system, dir, input, sandbox("read-only" | "workspace-write" | "danger-full-access")
 *
 * 내부에서는 codex exec --output-schema <파일> -o <파일> - 를 실행한다.
 * 프롬프트는 표준 입력으로 넘기고, 마지막 답은 -o 로 지정한 임시 파일에서 읽는다.
 * 실행 파일은 환경 변수 MYNA_CODEX로 바꿀 수 있다 (기본: codex). */
static bool n_codex(int argc, Value *a, Value *out) {
    if (argc < 1 || argc > 3) return nerr("codex(): codex(프롬프트, [유형], [옵션]) 형태로 써야 합니다");
    if (a[0].t != V_STR) return nerr("codex(): 프롬프트는 문자열이어야 합니다");
    Value spec = argc >= 2 ? a[1] : NIL_V;
    bool text_mode = spec.t == V_NIL || (spec.t == V_STR && strcmp(spec.as.s->chars, "string") == 0);
    Map *opt = NULL;
    if (argc == 3) {
        if (a[2].t != V_MAP) return nerr("codex(): 옵션은 맵이어야 합니다 (예: {model: \"gpt-5\"})");
        opt = a[2].as.m;
    }

    bool ok = false;
    Buf schema = {0}, prompt = {0}, so = {0}, se = {0}, ans = {0};
    Args args = {0};
    char *exe_abs = NULL;
    const char *dir = NULL, *model = NULL, *sandbox = NULL, *system = NULL, *input = NULL;
    int input_len = 0;
    char schemapath[] = "/tmp/myna-schema-XXXXXX", outpath[] = "/tmp/myna-out-XXXXXX";
    bool have_schema = false, have_out = false;

    if (opt) {
        for (int i = 0; i < opt->count; i++) {
            Entry *en = &opt->entries[i];
            if (en->key.t == V_UNDEF) continue;
            if (en->key.t != V_STR) { nerr("codex(): 옵션 이름은 문자열이어야 합니다"); goto done; }
            const char *k = en->key.as.s->chars;
            Value v = en->val;
            if (strcmp(k, "tools") == 0 || strcmp(k, "permission") == 0 || strcmp(k, "bare") == 0) {
                nerr("codex(): 옵션 %s는 claude()에서만 쓸 수 있습니다. codex()에서는 sandbox로 권한을 정합니다", k);
                goto done;
            }
            if (v.t != V_STR) { nerr("codex(): 옵션 %s는 문자열이어야 합니다", k); goto done; }
            const char *sv = v.as.s->chars;
            if (strcmp(k, "model") == 0)        model = sv;
            else if (strcmp(k, "sandbox") == 0) sandbox = sv;
            else if (strcmp(k, "system") == 0)  system = sv;
            else if (strcmp(k, "dir") == 0)     dir = sv;
            else if (strcmp(k, "input") == 0)   { input = sv; input_len = v.as.s->len; }
            else {
                nerr("codex(): 알 수 없는 옵션 '%s' (model, system, dir, input, sandbox)", k);
                goto done;
            }
        }
    }

    /* 표준 입력으로 넘길 내용: [system] + 프롬프트 + [input] */
    if (system) { buf_str(&prompt, system); buf_str(&prompt, "\n\n"); }
    buf_add(&prompt, a[0].as.s->chars, a[0].as.s->len);
    if (input) { buf_str(&prompt, "\n\n"); buf_add(&prompt, input, input_len); }

    /* 결과 유형은 {"value": 유형} 객체로 감싼 JSON Schema 파일로 넘긴다 */
    if (!text_mode) {
        buf_str(&schema, "{\"type\":\"object\",\"properties\":{\"value\":");
        const char *e = type_schema(&schema, spec, 0);
        if (e) { nerr("codex(): %s", e); goto done; }
        buf_str(&schema, "},\"required\":[\"value\"],\"additionalProperties\":false}");
        int fd = mkstemp(schemapath);
        if (fd < 0) { nerr("codex(): 임시 파일을 만들 수 없습니다"); goto done; }
        have_schema = true;
        for (int w = 0; w < schema.len;) {
            ssize_t r = write(fd, schema.p + w, schema.len - w);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { close(fd); nerr("codex(): 임시 파일에 쓸 수 없습니다"); goto done; }
            w += (int)r;
        }
        close(fd);
    }
    int ofd = mkstemp(outpath);
    if (ofd < 0) { nerr("codex(): 임시 파일을 만들 수 없습니다"); goto done; }
    have_out = true;

    const char *exe = getenv("MYNA_CODEX");
    if (!exe || !*exe) exe = "codex";
    if (strchr(exe, '/') && exe[0] != '/') {
        exe_abs = realpath(exe, NULL);
        if (exe_abs) exe = exe_abs;
    }
    args_add(&args, exe);
    args_add(&args, "exec");
    args_add(&args, "--skip-git-repo-check");
    args_add(&args, "--ephemeral");
    args_add(&args, "--color");
    args_add(&args, "never");
    if (model)   { args_add(&args, "--model"); args_add(&args, model); }
    if (sandbox) { args_add(&args, "--sandbox"); args_add(&args, sandbox); }
    if (!text_mode) { args_add(&args, "--output-schema"); args_add(&args, schemapath); }
    args_add(&args, "--output-last-message");
    args_add(&args, outpath);
    args_add(&args, "-");                       /* 프롬프트는 표준 입력에서 읽는다 */

    int status = 0;
    const char *e = spawn_capture(args.v, dir, prompt.p ? prompt.p : "", prompt.len, &so, &se, &status);
    if (e) { close(ofd); nerr("codex(): %s", e); goto done; }
    read_all(ofd, &ans);
    close(ofd);
    while (ans.len && (ans.p[ans.len - 1] == '\n' || ans.p[ans.len - 1] == '\r')) ans.p[--ans.len] = '\0';
    while (se.len && (se.p[se.len - 1] == '\n' || se.p[se.len - 1] == '\r')) se.p[--se.len] = '\0';

    if (status == 127 || status == 126) {
        nerr("codex(): %.300s — Codex CLI 설치 여부나 MYNA_CODEX 환경 변수를 확인하세요", se.len ? se.p : exe);
        goto done;
    }
    if (status != 0) {
        /* 오류 내용은 보통 표준 오류의 끝부분에 있다 */
        const char *tail = se.len > 600 ? se.p + se.len - 600 : (se.len ? se.p : "알 수 없는 오류");
        while (((unsigned char)*tail & 0xC0) == 0x80) tail++;      /* 한글 글자 중간에서 자르지 않게 */
        nerr("codex(): Codex 오류 (종료 코드 %d): %s", status, tail);
        goto done;
    }
    if (ans.len == 0) { nerr("codex(): 답이 비어 있습니다"); goto done; }

    if (text_mode) {
        *out = STR_V(str_new(ans.p, ans.len));
    } else {
        Value res, v;
        const char *je;
        if (!json_decode(ans.p, ans.len, &res, &je) || res.t != V_MAP || !map_get_cstr(res.as.m, "value", &v)) {
            nerr("codex(): Codex가 지정한 형식으로 답하지 않았습니다. 받은 답: %.400s", ans.p);
            goto done;
        }
        if (!type_matches(v, spec)) {
            tmp_push(res);
            Buf jb = {0};
            buf_json(&jb, v, 0);
            nerr("codex(): 받은 결과가 지정한 유형과 맞지 않습니다: %.400s", jb.p ? jb.p : "");
            free(jb.p);
            tmp_pop();
            goto done;
        }
        *out = v;
    }
    ok = true;

done:
    if (have_schema) unlink(schemapath);
    if (have_out) unlink(outpath);
    free(schema.p);
    free(prompt.p);
    free(so.p);
    free(se.p);
    free(ans.p);
    free(args.v);
    free(exe_abs);
    return ok;
}

static void define_native(const char *name, NativeFn f) {
    int g = global_slot(name, (int)strlen(name));   /* 배열이 커질 수 있으니 번호부터 받는다 */
    gvals[g] = NATIVE_V(f);
}

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "파일을 열 수 없습니다: %s\n", path); exit(74); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *buf = xrealloc(NULL, n + 1);
    size_t r = fread(buf, 1, n, f);
    buf[r] = '\0';
    fclose(f);
    return buf;
}

int main(int argc, char **argv) {
    bool dump = false;
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0) dump = true;
        else if (strcmp(argv[i], "--gc-stress") == 0) gc_stress = true;
        else path = argv[i];
    }
    if (!path) { fprintf(stderr, "사용법: myna [-d] [--gc-stress] 파일.myn\n"); return 64; }

    static const struct { const char *name; NativeFn fn; } natives[] = {
        {"clock", n_clock}, {"sqrt", n_sqrt}, {"floor", n_floor}, {"len", n_len},
        {"push", n_push}, {"pop", n_pop}, {"remove", n_remove}, {"keys", n_keys},
        {"values", n_values}, {"str", n_str}, {"num", n_num}, {"type", n_type},
        {"join", n_join}, {"split", n_split}, {"input", n_input},
        {"to_json", n_to_json}, {"from_json", n_from_json}, {"claude", n_claude},
        {"codex", n_codex},
    };
    for (size_t i = 0; i < sizeof natives / sizeof natives[0]; i++) define_native(natives[i].name, natives[i].fn);

    char *src = read_file(path);
    Fn *script = compile(src);          /* 컴파일 중에는 GC를 끈다 */
    if (!script) return 65;
    if (dump) { disassemble(script); return 0; }

    gc_on = true;
    bool ok = run(script);
    fflush(stdout);
    return ok ? 0 : 70;
}
