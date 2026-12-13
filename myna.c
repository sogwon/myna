/*
 * Myna 1.0 — 작고 빠른 바이트코드 인터프리터 언어 (C 구현)
 * Copyright (c) 2026 Sogwon Choé. MIT 라이선스 (LICENSE 파일 참고)
 *
 * 빌드:  cc -O2 -o myna myna.c -lm
 * 실행:  ./myna 파일.myn
 *        ./myna --version              버전 보기
 *        ./myna -d 파일.myn            컴파일된 바이트코드 보기
 *        ./myna --gc-stress 파일.myn   객체를 만들 때마다 GC 실행 (GC 검증용)
 *        ./myna --manual-gc 파일.myn   GC를 자동으로 돌리지 않고 gc()를 부를 때만 실행
 *
 * 전체 흐름:
 *   소스 코드 → [렉서] → 토큰 → [컴파일러(Pratt 파서)] → 바이트코드 → [VM]
 *
 * v0.2에서 추가된 것:
 *   - 리스트 [1, 2, 3], 맵 {이름: "값"}, 인덱스 a[i], 필드 m.이름
 *   - for x in 리스트/맵/문자열, break, continue
 *   - 복합 대입 += -= *= /=, 포함 검사 x in y
 *   - 마크-스윕 가비지 컬렉터 (문자열, 리스트, 맵)
 *   - 내장 함수: len type split input args log sleep
 *   - 리스트/맵의 메서드: push remove sort sort_by_value (리스트와 맵 공통), shift pop (리스트만)
 *     리스트의 없는 자리 읽기 xs[9]는 맵의 없는 키처럼 nil
 *     점 형태로만 부른다 (리스트/맵에는 +를 쓰지 않는다. remove, keys, values는 없앰)
 *   - 합친 명령어: n - 1 → SUB_K, if n < 2 → JLT_K, x = ... → SET_*_POP
 *   - to_json / from_json
 *
 * v0.3에서 추가된 것:
 *   - 선택적 유형 표기: let 나이: int = 29,  fn f(a: [string]) -> {이름: string} { }
 *     유형: int number string bool any list map fn, [T], {키: T}, ["a", "b"](이 중 하나), T?
 *     유형을 적은 변수·매개변수·반환값은 실행 중에 검사한다 (적지 않으면 예전과 같음)
 *   - AI 에이전트: 파일 맨 위에서 agent로 선언하고, ask와 프롬프트 블록으로 부른다
 *       agent claude                            처음 선언한 에이전트가 기본값
 *       agent 검토자 = codex {model: "..."}
 *       let n = ask(검토자) -> int 뒤에 주석 모양의 프롬프트 블록 (안에서 ${식} 사용)
 *   - free 이름: 변수를 명시적으로 해제한다 (값은 다음 GC 때 회수)
 *   - 호출은 반드시 괄호를 붙인다: print(값, ...), ask(), ask(이름)
 *   - 대괄호 안과 맵의 키는 일반 식이다: m["이름"], m[변수], xs[i + 1], {"이름": 값, 변수: 값}
 *     (m.이름 표기는 없앰. 키 자리의 ${ }도 없앰)
 *   - 문자열 안의 ${식}은 그 자리에 식의 값을 넣는다: "합: ${x}"
 *     (유형 표기의 키는 이름 그대로 적는다: {이름: string})
 *   - 유형 이름을 함수처럼 부르면 값을 그 유형으로 바꾼다: string(x), number(x), int(x), bool(x), list(x), map(x)
 *     (str, num, join은 없앰. join(xs, 구분자)는 string(xs, 구분자))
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
    if (!p && n) { fprintf(stderr, "out of memory\n"); exit(70); }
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
static unsigned char *gfreed;  /* free로 해제한 전역 변수인지 (오류 메시지를 구분하려고 둔다) */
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
static bool gc_manual;                  /* --manual-gc: gc()를 부를 때만 수집한다 */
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
    if (gc_on && !gc_manual && (gc_stress || bytes_alloc > next_gc)) collect();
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

/* 두 값이 같은지. 리스트와 맵은 내용을 비교한다:
 *   리스트: 길이가 같고 같은 자리의 원소가 모두 같다
 *   맵:     키가 같고 키마다 값이 같다 (넣은 순서는 따지지 않는다)
 * 자기 자신을 담은 값처럼 끝없이 깊은 경우에는 같은 객체일 때만 같다고 본다 */
#define EQ_DEPTH_MAX 200
static bool map_get(Map *m, Value k, Value *out);
static bool values_equal_d(Value a, Value b, int depth);
static bool values_equal(Value a, Value b) { return values_equal_d(a, b, 0); }
static bool values_equal_d(Value a, Value b, int depth) {
    if (a.t != b.t) return false;
    switch (a.t) {
    case V_NIL:    return true;
    case V_BOOL:   return a.as.b == b.as.b;
    case V_NUM:    return a.as.n == b.as.n;
    case V_STR:    return a.as.s == b.as.s ||
                          (a.as.s->len == b.as.s->len && a.as.s->hash == b.as.s->hash &&
                           memcmp(a.as.s->chars, b.as.s->chars, a.as.s->len) == 0);
    case V_LIST: {
        List *x = a.as.l, *y = b.as.l;
        if (x == y) return true;
        if (x->count != y->count || depth >= EQ_DEPTH_MAX) return false;
        for (int i = 0; i < x->count; i++)
            if (!values_equal_d(x->items[i], y->items[i], depth + 1)) return false;
        return true;
    }
    case V_MAP: {
        Map *x = a.as.m, *y = b.as.m;
        if (x == y) return true;
        if (x->live != y->live || depth >= EQ_DEPTH_MAX) return false;
        for (int i = 0; i < x->count; i++) {
            Value other;
            if (x->entries[i].key.t == V_UNDEF) continue;
            if (!map_get(y, x->entries[i].key, &other)) return false;
            if (!values_equal_d(x->entries[i].val, other, depth + 1)) return false;
        }
        return true;
    }
    case V_FN:     return a.as.f == b.as.f;
    case V_NATIVE: return a.as.nat == b.as.nat;
    default:       return false;
    }
}

/* 맵 키로 쓸 수 있는 값: 문자열, 숫자, 불리언 */
static bool valid_key(Value k) { return k.t == V_STR || k.t == V_NUM || k.t == V_BOOL; }

/* 예약어(if, let, list, ...)와 같은 글자는 맵의 키로 쓸 수 없다.
 * 맵을 만들 때, m[키] = 값으로 넣을 때, JSON을 읽을 때 모두 검사한다 */
static bool is_reserved_word(const char *s, int n);
static bool reserved_key_value(Value k) {
    if (k.t != V_STR) return false;
    Str *s = k.as.s;
    /* 빠른 거름: 예약어는 영문 소문자 2~8자이고, 첫 글자마다 가능한 길이가 정해져 있다 (비트 n = 길이 n) */
    static const uint16_t lens[26] = {
        ['a' - 'a'] = 1 << 3 | 1 << 5,          /* and any ask agent */
        ['b' - 'a'] = 1 << 4 | 1 << 5,          /* bool break */
        ['c' - 'a'] = 1 << 8,                   /* continue */
        ['e' - 'a'] = 1 << 4,                   /* else */
        ['f' - 'a'] = 1 << 2 | 1 << 3 | 1 << 4 | 1 << 5,   /* fn for free false */
        ['i' - 'a'] = 1 << 2 | 1 << 3,          /* if in int */
        ['l' - 'a'] = 1 << 3 | 1 << 4,          /* let list */
        ['m' - 'a'] = 1 << 3,                   /* map */
        ['n' - 'a'] = 1 << 3 | 1 << 6,          /* nil not number */
        ['o' - 'a'] = 1 << 2,                   /* or */
        ['p' - 'a'] = 1 << 5,                   /* print */
        ['r' - 'a'] = 1 << 6,                   /* return */
        ['s' - 'a'] = 1 << 6,                   /* string */
        ['t' - 'a'] = 1 << 4,                   /* true */
        ['w' - 'a'] = 1 << 5,                   /* while */
    };
    unsigned c = (unsigned char)s->chars[0] - 'a';
    if (s->len > 8 || c >= 26 || !(lens[c] >> s->len & 1)) return false;
    return is_reserved_word(s->chars, s->len);
}
#define RESERVED_KEY_MSG "reserved word '%s' cannot be used as a map key"
/* 에이전트 CLI가 낸 출력의 겉봉투를 읽을 때는 검사를 잠시 끈다 (알맹이는 꺼낸 뒤에 따로 검사한다) */
static bool json_allow_reserved;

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
    case V_NATIVE: buf_str(b, "<native fn>"); break;
    default:       buf_str(b, "<undefined>"); break;
    }
}

/* ---------- 로그 파일 ----------
 * 실행하는 동안 화면에 오간 것을 로그 파일에도 그대로 남긴다. 일시는 시작과 종료 줄에만 적는다:
 *
 *   # 스크립트파일명
 *   (빈 줄)
 *   (yyyy-mm-dd hh:mm:ss 시작)
 *   (빈 줄)
 *   print()가 출력한 줄, input()의 안내 글과 입력받은 글, 오류 메시지 — 화면에 나온 그대로
 *   log(값, ...)로 남긴 줄 — 화면에는 없고 로그에만
 *   [ask] 에이전트이름: 보낸 프롬프트 (100자까지, 넘으면 말줄임표)
 *   [answer] 에이전트이름: 돌려받은 결과
 *   (빈 줄)
 *   (yyyy-mm-dd hh:mm:ss 종료)
 *
 * 앞선 실행의 기록이 있으면 "# 스크립트파일명" 앞에 빈 줄을 하나 둔다.
 * 로그 파일은 --log 경로 로 정하고, 정하지 않으면 스크립트 이름의 .myn을 .log로 바꾼 파일이다.
 * 파일은 처음 쓸 때 열고, 실행할 때마다 뒤에 이어 쓴다. 열 수 없으면 한 번 알리고 기록을 끈다 */
static char *log_path;
static const char *log_script = "";             /* 실행 중인 스크립트 파일 이름 (폴더 제외) */
static FILE *log_file;
static bool log_off;
static void log_stamp(const char *what) {        /* "(yyyy-mm-dd hh:mm:ss 시작)" 한 줄 */
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", localtime(&now));
    fprintf(log_file, "(%s %s)\n", stamp, what);
}
static void log_close(void) {                   /* 프로그램이 끝날 때 (정상 종료든 오류든) 종료 줄을 쓴다 */
    if (!log_file) return;
    fputc('\n', log_file);
    log_stamp("end");
    fclose(log_file);
    log_file = NULL;
}
static bool log_open(void) {
    if (log_file) return true;
    if (log_off || !log_path) return false;
    log_file = fopen(log_path, "a");
    if (!log_file) {
        log_off = true;
        fprintf(stderr, "cannot open log file '%s'; logging is disabled: %s\n", log_path, strerror(errno));
        return false;
    }
    fseek(log_file, 0, SEEK_END);
    if (ftell(log_file) > 0) fputc('\n', log_file); /* 앞선 실행의 기록과 한 줄 띄운다 */
    fprintf(log_file, "# %s\n\n", log_script);
    log_stamp("start");
    fputc('\n', log_file);
    atexit(log_close);
    return true;
}
/* 글 한 덩이와 줄바꿈을 로그에 쓴다. tag가 있으면 "[tag] "를 앞에 붙인다 (화면에 없는 줄의 표시).
 * flush: 바로 파일에 쓴다 (오류, 입력, log(), 에이전트). print는 속도 때문에 모아서 쓴다 */
static void log_line(const char *tag, const char *text, int len, bool flush) {
    if (!log_open()) return;
    if (tag) fprintf(log_file, "[%s] ", tag);
    if (len > 0) fwrite(text, 1, len, log_file);
    fputc('\n', log_file);
    if (flush) fflush(log_file);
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
 * 2.5 JSON 변환 (to_json / from_json / 에이전트 결과 읽기)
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
    if (depth > 64) return "the value is nested too deeply or contains itself";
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
        return "functions cannot be converted to JSON";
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
            if (cp < 0) { j->err = "invalid \\u escape"; free(b.p); return NULL; }
            if (cp >= 0xD800 && cp <= 0xDBFF && j->end - j->p >= 6 && j->p[0] == '\\' && j->p[1] == 'u') {
                j->p += 2;
                int lo = jp_hex4(j);
                if (lo >= 0xDC00 && lo <= 0xDFFF) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            }
            buf_utf8(&b, (unsigned)cp);
            break;
        }
        default:
            j->err = "invalid escape";
            free(b.p);
            return NULL;
        }
    }
    if (j->p >= j->end) { j->err = "unterminated string"; free(b.p); return NULL; }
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
    if (depth > 200) { j->err = "JSON is nested too deeply"; return false; }
    jp_ws(j);
    if (j->p >= j->end) { j->err = "JSON ended unexpectedly"; return false; }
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
            j->err = "expected ',' or ']' in list";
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
            if (j->p >= j->end || *j->p != '"') { j->err = "object keys must be strings"; tmp_pop(); return false; }
            Str *k = jp_string(j);
            if (!k) { tmp_pop(); return false; }
            if (!json_allow_reserved && reserved_key_value(STR_V(k))) {
                static char msg[96];
                snprintf(msg, sizeof msg, RESERVED_KEY_MSG, k->chars);
                j->err = msg;
                tmp_pop();
                return false;
            }
            tmp_push(STR_V(k));
            jp_ws(j);
            if (j->p >= j->end || *j->p != ':') { j->err = "expected ':' after key"; tmp_pop(); tmp_pop(); return false; }
            j->p++;
            Value v;
            if (!jp_value(j, &v, depth + 1)) { tmp_pop(); tmp_pop(); return false; }
            map_set(m, STR_V(k), v);
            tmp_pop();
            jp_ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == '}') { j->p++; break; }
            j->err = "expected ',' or '}' in object";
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
        if (e == j->p || e > j->end) { j->err = "invalid number"; return false; }
        j->p = e;
        *out = NUM_V(d);
        return true;
    }
    j->err = "unknown JSON value";
    return false;
}
/* 성공하면 true. *out은 루트에 없으므로, 받은 쪽이 객체를 더 만들기 전에 보호해야 한다. */
static bool json_decode(const char *s, int n, Value *out, const char **err) {
    JP j = {s, s + n, NULL};
    if (!jp_value(&j, out, 0)) { *err = j.err; return false; }
    jp_ws(&j);
    if (j.p != j.end) { *err = "unexpected characters after JSON"; return false; }
    return true;
}

/* ============================================================
 * 2.6 유형 (변수 표기, 실행 시 검사, 에이전트 결과 형식에 함께 쓰인다)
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

/* 유형을 사람이 읽는 글자로: [string], {이름: string, 나이: int?}, ["a", "b"] */
static void type_to_str(Buf *b, Value spec) {
    if (spec.t == V_STR) {
        const char *s = spec.as.s->chars;
        int n = spec.as.s->len;
        if (!memchr(s, '|', n)) { buf_add(b, s, n); return; }
        for (int i = 0, start = 0; i <= n; i++) {
            if (i < n && s[i] != '|') continue;
            buf_add(b, start ? ", " : "[", start ? 2 : 1);
            buf_add(b, "\"", 1);
            buf_add(b, s + start, i - start);
            buf_add(b, "\"", 1);
            start = i + 1;
        }
        buf_add(b, "]", 1);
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

/* 유형 → JSON Schema (에이전트에 결과 형식을 알려줄 때). 실패하면 오류 메시지 */
static const char *type_schema(Buf *b, Value spec, int depth) {
    static char msg[200];
    if (depth > 32) return "the result type is nested too deeply";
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
                if (z == x) return "a choice list ([\"a\", \"b\"]) contains an empty item";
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
            return "any and fn cannot be used in an agent's result type";
        } else {
            snprintf(msg, sizeof msg, "unknown result type: %.40s (string, number, int, bool, \"a\"|\"b\", [type], {key: type})", s);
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
        if (spec.as.l->count != 1) return "a list type must hold exactly one element type, like [string]";
        buf_str(b, "{\"type\":\"array\",\"items\":");
        const char *e = type_schema(b, spec.as.l->items[0], depth + 1);
        if (e) return e;
        buf_add(b, "}", 1);
        return NULL;
    }
    if (spec.t == V_MAP) {
        Map *m = spec.as.m;
        if (m->live == 0) return "a map type needs at least one key";
        buf_str(b, "{\"type\":\"object\",\"properties\":{");
        bool first = true;
        for (int i = 0; i < m->count; i++) {
            Entry *en = &m->entries[i];
            if (en->key.t == V_UNDEF) continue;
            if (en->key.t != V_STR) return "map type keys must be strings";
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
    return "a result type must be a basic type (number, etc.), a list ([type]), or a map ({key: type})";
}

/* ============================================================
 * 2.7 AI 에이전트 목록 (파일 맨 위의 agent 선언이 채운다)
 *
 * 에이전트는 모두 명령줄 프로그램(CLI)을 실행하는 방식으로 부른다. API 키는 다루지 않는다.
 * 종류:
 *   claude   Claude Code   claude -p --output-format json [--json-schema ...] -- 프롬프트
 *   codex    Codex CLI     codex exec --skip-git-repo-check -- 프롬프트
 *   gemini   Gemini CLI    gemini -p 프롬프트
 *   cli      그 밖의 프로그램 (옵션 cmd 필수):  cmd [args...] 프롬프트  → 표준 출력이 답
 * ============================================================ */
typedef struct {
    const char *name, *cmd;         /* cmd: 기본 실행 파일 */
    const char *pre[3];             /* 항상 붙는 앞쪽 인자 */
    const char *model_flag;         /* 모델을 넘기는 인자 (없으면 model 옵션을 쓸 수 없다) */
    const char *prompt_flag;        /* 프롬프트 바로 앞에 붙는 인자 */
    bool claude;                    /* Claude Code 전용 처리 (JSON 출력, --json-schema) */
} AgentKind;
static const AgentKind agent_kinds[] = {
    {"claude", "claude", {NULL},                              "--model", "--", true},
    {"codex",  "codex",  {"exec", "--skip-git-repo-check"},   "--model", "--", false},
    {"gemini", "gemini", {NULL},                              "--model", "-p", false},
    {"cli",    NULL,     {NULL},                              NULL,      NULL, false},
};
#define NAGENT_KINDS ((int)(sizeof agent_kinds / sizeof agent_kinds[0]))
#define AGENT_KIND_NAMES "claude, codex, gemini, cli"

/* 선언된 에이전트 하나. 옵션은 선언할 때 정해지고 실행 중에는 바뀌지 않는다. */
typedef struct {
    char *name;
    const AgentKind *kind;
    char *cmd, *model, *system, *dir;           /* 공통 옵션 */
    char **args;                                /* 공통 옵션: 덧붙일 실행 인자 */
    int nargs;
    char *permission, *tools;                   /* claude 전용 (tools는 쉼표로 이은 것) */
    bool bare;
} Agent;
#define AGENTS_MAX 64
static Agent agents[AGENTS_MAX];                /* 0번이 기본 에이전트 */
static int nagents;

/* ask 호출이 부르는 내장 함수 (아래에서 정의) */
static bool n_agent(int argc, Value *a, Value *out);
static bool n_string(int argc, Value *a, Value *out);
static bool n_number(int argc, Value *a, Value *out);
static bool n_int(int argc, Value *a, Value *out);
static bool n_bool(int argc, Value *a, Value *out);
static bool n_list(int argc, Value *a, Value *out);
static bool n_map(int argc, Value *a, Value *out);
static bool n_shift(int argc, Value *a, Value *out);
static bool n_pop(int argc, Value *a, Value *out);
static bool n_push(int argc, Value *a, Value *out);
static bool n_remove(int argc, Value *a, Value *out);
static bool n_sort(int argc, Value *a, Value *out);
static bool n_sort_by_value(int argc, Value *a, Value *out);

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
    X(OP_DEF_GLOBAL, F_GLOBAL) X(OP_FREE_GLOBAL, F_GLOBAL)                                                            \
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
    X(OP_CALL, F_U8) X(OP_INVOKE, F_U8) X(OP_RETURN, F_NONE) X(OP_PRINT, F_U8)                                \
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
    if (nglobals == 0xffff) { fprintf(stderr, "too many global variables\n"); exit(65); }
    if (nglobals == cglobals) {
        cglobals = cglobals < 16 ? 16 : cglobals * 2;
        gnames = xrealloc(gnames, cglobals * sizeof(char *));
        gvals = xrealloc(gvals, cglobals * sizeof(Value));
        gtypes = xrealloc(gtypes, cglobals * sizeof(Value));
        gfreed = xrealloc(gfreed, cglobals);
    }
    gnames[nglobals] = xstrndup(s, len);
    gvals[nglobals] = UNDEF_V;
    gtypes[nglobals] = UNDEF_V;
    gfreed[nglobals] = 0;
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
    T_INTERP,               /* ${  (문자열 밖에서는 쓰지 않는다. 안내 오류용) */
    T_TYPE,                 /* 유형 이름: int number string bool any list map */
    T_AGENT, T_AND, T_ASK, T_BREAK, T_CONTINUE, T_ELSE, T_FALSE, T_FN, T_FOR, T_FREE, T_IF, T_IN, T_LET,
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
        {"agent", T_AGENT}, {"and", T_AND}, {"ask", T_ASK}, {"break", T_BREAK}, {"continue", T_CONTINUE}, {"else", T_ELSE},
        {"false", T_FALSE}, {"fn", T_FN}, {"for", T_FOR}, {"free", T_FREE}, {"if", T_IF}, {"in", T_IN},
        {"let", T_LET}, {"nil", T_NIL}, {"not", T_NOT}, {"or", T_OR}, {"print", T_PRINT},
        {"return", T_RETURN}, {"true", T_TRUE}, {"while", T_WHILE},
    };
    for (size_t i = 0; i < sizeof kw / sizeof kw[0]; i++)
        if ((int)strlen(kw[i].k) == n && memcmp(kw[i].k, s, n) == 0) return kw[i].t;
    /* 유형 이름도 예약어다. 변수나 함수 이름으로 쓸 수 없다 */
    static const char *const types[] = {"int", "number", "string", "bool", "any", "list", "map"};
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++)
        if ((int)strlen(types[i]) == n && memcmp(types[i], s, n) == 0) return T_TYPE;
    return T_IDENT;
}

static bool is_reserved_word(const char *s, int n) { return keyword(s, n) != T_IDENT; }

/* 여는 따옴표 다음부터 닫는 따옴표까지 읽는다.
 * ${식} 안은 코드이므로 그 안의 따옴표는 문자열을 닫지 않는다: "이름: ${m["이름"]}" */
static bool lex_string_rest(void) {
    while (peek() != '"') {
        if (at_end()) return false;
        if (peek() == '\n') L.line++;
        if (peek() == '\\' && peek2() != '\0') { adv(); adv(); continue; }
        if (peek() == '$' && peek2() == '{') {
            adv(); adv();
            for (int depth = 1; depth > 0;) {
                if (at_end()) return false;
                char c = adv();
                if (c == '\n') L.line++;
                else if (c == '{') depth++;
                else if (c == '}') depth--;
                else if (c == '"' && !lex_string_rest()) return false;
            }
            continue;
        }
        adv();
    }
    adv();
    return true;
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
        return err_tok("use 'not' instead of '!'");
    case '$':
        if (lmatch('{')) return make(T_INTERP);
        return err_tok("'$' can only be used in the form ${expr}");
    case '"':
        if (!lex_string_rest()) return err_tok("unterminated string");
        return make(T_STRING);
    }
    return err_tok("unknown character");
}

/* ============================================================
 * 5. 컴파일러: 토큰 → 바이트코드 (한 번 훑으면서 바로 생성)
 * ============================================================ */
typedef struct { Token cur, prev; bool had_error, panic; } Parser;
static Parser P;

typedef struct { Token name; int depth; Value type; bool freed; } Local;   /* type: 없으면 V_UNDEF, freed: free로 해제함 */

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
    char where[160] = "";
    if (t->type == T_EOF) snprintf(where, sizeof where, " at end of file");
    else if (t->type != T_ERROR) snprintf(where, sizeof where, " near '%.*s'", t->len > 100 ? 100 : t->len, t->start);
    char line[1024];
    int n = snprintf(line, sizeof line, "[line %d] Error%s: %s", t->line, where, msg);
    if (n >= (int)sizeof line) n = (int)sizeof line - 1;
    fprintf(stderr, "%s\n", line);
    log_line(NULL, line, n, true);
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
/* 유형 표기나 agent 옵션처럼 실행 전에 값이 정해져야 하는 자리의 문자열(P.prev)에는 ${식}을 쓸 수 없다 */
static void no_interp(void) {
    for (int i = 1; i + 2 < P.prev.len; i++) {
        if (P.prev.start[i] == '\\') { i++; continue; }
        if (P.prev.start[i] == '$' && P.prev.start[i + 1] == '{') {
            error("${expr} cannot be used in a string here (write \\$ for a literal dollar sign)");
            return;
        }
    }
}
/* 새 이름을 받는 자리. 유형 이름이 오면 예약어라고 알려 준다 */
static void consume_name(const char *m) {
    if (check(T_TYPE)) error_cur("type names (int, number, string, bool, any, list, map) are reserved words and cannot be used as names");
    else consume(T_IDENT, m);
}
static char *unescape(Token t, int *len);
/* 맵 유형 표기({이름: 유형})의 키 자리에 예약어가 왔으면 오류를 내고 true */
static bool bad_key(void) {
    if (!check(T_IDENT) && !check(T_NUMBER) && !check(T_STRING) && !check(T_INTERP) &&
        is_reserved_word(P.cur.start, P.cur.len)) {
        error_cur("reserved words cannot be used as map keys; use a different name");
        return true;
    }
    return false;
}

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
    if (i > 0xffff) { error("too many constants"); return 0; }
    return i;
}
static void emit_const(Value v) { op16(OP_CONST, make_const(v)); }

static int emit_jump(uint8_t o) { op16(o, 0xffff); return chunk()->count - 2; }
static void patch_jump(int at) {
    int d = chunk()->count - at - 2;
    if (d > 0xffff) error("jump distance is too long");
    mark_target();
    chunk()->code[at] = (d >> 8) & 0xff;
    chunk()->code[at + 1] = d & 0xff;
}
static void emit_loop(int start) {
    op(OP_LOOP);
    int d = chunk()->count - start + 2;
    if (d > 0xffff) error("loop body is too long");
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
    c->locals[c->nlocals++] = (Local){{T_IDENT, "", 0, 0}, 0, UNDEF_V, false};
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
    if (C->nlocals == 256) { error("too many local variables in one function"); return; }
    C->locals[C->nlocals++] = (Local){name, C->depth, type, false};
}
static void add_local(Token name) { add_local_typed(name, UNDEF_V); }
static Token synthetic(const char *s) { return (Token){T_IDENT, s, (int)strlen(s), P.prev.line}; }
static int resolve_local(Token *name) {
    for (int i = C->nlocals - 1; i >= 0; i--) {
        Local *l = &C->locals[i];
        if (l->name.len == name->len && memcmp(l->name.start, name->start, name->len) == 0) {
            if (l->freed) error_at(name, "this variable was released with free; declare it again with let to reuse it");
            return i;
        }
    }
    return -1;
}

/* ---------- 유형 표기 ----------
 * int number string bool any list map fn,  [T],  {키: T},  ["a", "b"](이 중 하나),  T?   */
static Value parse_type(void) {
    Value t;
    if (match(T_LBRACKET)) {
        if (check(T_STRING)) {
            /* ["a", "b", ...]: 이 문자열들 중 하나 (선택지). 안에서는 "a|b" 한 문자열로 다룬다 */
            Buf b = {0};
            int n = 0;
            do {
                if (check(T_RBRACKET)) break;
                consume(T_STRING, "a choice list can only contain strings");
                if (P.panic) break;
                no_interp();
                if (memchr(P.prev.start + 1, '|', P.prev.len - 2)) error("a choice string cannot contain the '|' character");
                if (n++) buf_add(&b, "|", 1);
                buf_add(&b, P.prev.start + 1, P.prev.len - 2);
            } while (match(T_COMMA));
            consume(T_RBRACKET, "expected ']' at the end of the choice list");
            if (n < 2 && !P.panic) error("a choice list needs at least two items, like [\"a\", \"b\"]");
            t = STR_V(str_new(b.p ? b.p : "", b.len));
            free(b.p);
        } else {
            Value inner = parse_type();
            consume(T_RBRACKET, "expected ']' at the end of the list type");
            List *l = list_new();
            list_push(l, inner);
            t = LIST_V(l);
        }
    } else if (match(T_LBRACE)) {
        Map *m = map_new();
        while (!check(T_RBRACE) && !check(T_EOF)) {
            Str *k;
            if (bad_key()) break;
            if (match(T_IDENT)) k = str_new(P.prev.start, P.prev.len);
            else if (match(T_STRING)) {                      /* "글자": 이름으로 적을 수 없는 키 */
                no_interp();
                int kl;
                char *kb = unescape(P.prev, &kl);
                k = str_new(kb, kl);
                free(kb);
            }
            else if (check(T_INTERP)) { error_cur("${ } cannot be used in a type key; write a name or \"text\""); break; }
            else { error_cur("expected a key name in the map type"); break; }
            if (reserved_key_value(STR_V(k))) { error("reserved words cannot be used as map keys"); break; }
            consume(T_COLON, "expected ':' after the map type key");
            map_set(m, STR_V(k), parse_type());
            if (!match(T_COMMA)) break;
        }
        consume(T_RBRACE, "expected '}' at the end of the map type");
        if (m->live == 0) error("a map type needs at least one key (use map to accept any map)");
        t = MAP_V(m);
    } else if (check(T_STRING)) {
        error_cur("the \"a\"|\"b\" notation is not supported; write choices as a list: [\"a\", \"b\"]");
        advance();
        while (match(T_PIPE)) { if (check(T_STRING)) advance(); }
        return STR_V(str_new("any", 3));
    } else if (match(T_TYPE) || match(T_FN) || match(T_IDENT)) {
        const char *s = P.prev.type == T_FN ? "fn" : P.prev.start;
        int n = P.prev.type == T_FN ? 2 : P.prev.len;
        if (!is_prim_type(s, n))
            error("unknown type (int, number, string, bool, any, list, map, fn, [T], {key: T}, [\"a\", \"b\"], T?)");
        t = STR_V(str_new(s, n));
    } else {
        error_cur("expected a type");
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
    snprintf(w, sizeof w, "the return value of function '%s'", C->fn->name);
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

/* 문자열 토큰의 따옴표를 떼고 \n \t \" 같은 표기를 푼다. 돌려준 메모리는 호출한 쪽이 free */
static char *unescape(Token t, int *len) {
    const char *s = t.start + 1;
    int n = t.len - 2, j = 0;
    char *buf = xrealloc(NULL, n + 1);
    for (int i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) {
            char e = s[++i];
            buf[j++] = e == 'n' ? '\n' : e == 't' ? '\t' : e;
        } else {
            buf[j++] = s[i];
        }
    }
    buf[j] = '\0';
    if (len) *len = j;
    return buf;
}

/* 문자열 조각(이스케이프 처리 전)을 상수로 올린다 */
static void emit_str_piece(const char *p, int n) {
    int len;
    char *buf = unescape((Token){T_STRING, p - 1, n + 2, 0}, &len);
    emit_const(STR_V(str_new(buf, len)));
    free(buf);
}

/* 문자열. "합: ${x}"처럼 ${식}이 있으면 그 자리에 식의 값을 넣는다:
 *   "글1" + (식) + "글2" + ...   로 컴파일한다. 글자 그대로의 ${ 는 \$ 로 적는다. */
static void string(bool ca) {
    (void)ca;
    Token t = P.prev;
    const char *p = t.start + 1, *end = t.start + t.len - 1, *piece = p;
    bool any = false;
    for (; p < end; p++) {
        if (*p == '\\' && p + 1 < end) { p++; continue; }
        if (*p != '$' || p + 1 >= end || p[1] != '{') continue;

        emit_str_piece(piece, (int)(p - piece));
        if (any) op(OP_ADD);
        any = true;

        /* ${ 뒤의 식을 그 자리에서 컴파일한다. 끝나면 렉서와 토큰을 원래대로 돌려놓는다 */
        Token saved_cur = P.cur;
        const char *saved_lstart = L.start, *saved_lcur = L.cur;
        int saved_line = L.line, line = t.line;
        for (const char *q = p; q < end; q++) if (*q == '\n') line--;   /* t.line은 문자열이 끝난 줄 */
        L.cur = p + 2;
        L.line = line;
        advance();
        if (check(T_RBRACE)) error_cur("expected an expression inside ${ }");
        else expression();
        bool ok = check(T_RBRACE);
        if (!ok) error_cur("${expr} in a string must be closed with '}'");
        const char *after = L.cur;              /* 닫는 '}' 바로 뒤 */
        L.start = saved_lstart; L.cur = saved_lcur; L.line = saved_line;
        P.cur = saved_cur;
        P.prev = t;
        if (!ok) return;
        op(OP_ADD);
        p = after - 1;
        piece = after;
    }
    if (!any) { emit_str_piece(piece, (int)(end - piece)); return; }
    if (end > piece) { emit_str_piece(piece, (int)(end - piece)); op(OP_ADD); }
}

static void literal(bool ca) {
    (void)ca;
    switch (P.prev.type) {
    case T_TRUE:  op(OP_TRUE); break;
    case T_FALSE: op(OP_FALSE); break;
    default:      op(OP_NIL); break;
    }
}

static void grouping(bool ca) { (void)ca; expression(); consume(T_RPAREN, "expected ')'"); }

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
        snprintf(w, sizeof w, "variable '%.*s'", name.len, name.start);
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
            if (++argc > 255) error("too many arguments");
        } while (match(T_COMMA));
    }
    consume(T_RPAREN, "expected ')' after the argument list");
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

/* 키 하나를 읽어 스택에 올리는 코드를 만든다. 맵을 만들 때({키: 값})와 대괄호 안(m[키], xs[0])에서 같이 쓴다.
 * 키는 일반 식이다: m["이름"], m[변수], xs[i + 1], {"이름": 값}, {변수: 값}.
 * 따옴표 없는 이름은 변수로 읽는다. 읽지 못했으면 false */
static bool key_expr(void) {
    if (check(T_INTERP)) {
        error_cur("${ } cannot be used as a key; write the expression directly: m[name], xs[i + 1], {name: value}");
        return false;
    }
    expression();
    return !P.panic;
}

static void index_(bool can_assign) {
    if (!key_expr()) return;
    if (!check(T_RBRACKET)) {
        error_cur("only one expression is allowed inside brackets: m[\"name\"], xs[i]");
        return;
    }
    advance();
    finish_index(can_assign);
}

/* m.이름 은 m["이름"] 과 같다 */
/* m.이름 표기는 없다. 맵의 값은 m["이름"]이나 m[키변수]로만 읽고 쓴다 */
/* 리스트와 맵의 메서드. 대상.이름(인자) 형태로만 부른다 */
static const struct { const char *name; NativeFn fn; int min, max; } methods[] = {
    {"shift", n_shift, 0, 0}, {"pop", n_pop, 0, 0}, {"push", n_push, 1, 1},
    {"remove", n_remove, 1, 1}, {"sort", n_sort, 0, 0}, {"sort_by_value", n_sort_by_value, 0, 0},
};
#define NMETHODS ((int)(sizeof methods / sizeof methods[0]))
static int find_method(const char *name, int len) {
    for (int i = 0; i < NMETHODS; i++)
        if ((int)strlen(methods[i].name) == len && memcmp(methods[i].name, name, len) == 0) return i;
    return -1;
}

/* 대상.메서드(인자...). 점 뒤에는 메서드 호출만 올 수 있다 (맵의 값은 m["이름"]으로 읽는다) */
static void dot(bool can_assign) {
    (void)can_assign;
    if (!check(T_IDENT) && !check(T_TYPE)) { error_at(&P.cur, "expected a method name after '.': xs.push(value)"); return; }
    advance();
    Token name = P.prev;
    int mi = name.type == T_IDENT ? find_method(name.start, name.len) : -1;
    if (!check(T_LPAREN)) {
        if (mi >= 0) error("methods are called with parentheses: xs.push(value)");
        else error("the m.name notation is not supported; write map values as m[\"name\"]");
        return;
    }
    if (mi < 0) {
        if (name.len == 3 && memcmp(name.start, "set", 3) == 0)
            error("there is no set method; to put a value in a map, write m[key] = value");
        else if (name.len == 3 && memcmp(name.start, "add", 3) == 0)
            error("there is no add method; to merge maps, write m.push(map)");
        else
            error("unknown method; available methods: shift pop push remove sort sort_by_value");
    }
    advance();
    int argc = 0;
    if (!check(T_RPAREN)) {
        do {
            expression();
            if (++argc > 250) error("too many arguments");
        } while (match(T_COMMA));
    }
    consume(T_RPAREN, "expected ')' after the argument list");
    if (mi < 0) return;
    if (argc < methods[mi].min || argc > methods[mi].max) {
        char msg[160];
        if (methods[mi].min == methods[mi].max)
            snprintf(msg, sizeof msg, "%s(): expected %d argument(s) but got %d", methods[mi].name, methods[mi].min, argc);
        else
            snprintf(msg, sizeof msg, "%s(): expected %d to %d arguments but got %d", methods[mi].name, methods[mi].min, methods[mi].max, argc);
        error(msg);
        return;
    }
    emit_const(NATIVE_V(methods[mi].fn));
    op8(OP_INVOKE, argc);
}

static void list_lit(bool ca) {
    (void)ca;
    int n = 0;
    while (!check(T_RBRACKET) && !check(T_EOF)) {
        expression();
        n++;
        if (!match(T_COMMA)) break;
    }
    consume(T_RBRACKET, "expected ']' at the end of the list");
    if (n > 0xffff) error("too many list elements");
    op16(OP_LIST, n);
}

/* {"이름": 값, 변수: 값} — 키는 일반 식이다. 따옴표 없는 이름은 변수로 읽는다 */
static void map_lit(bool ca) {
    (void)ca;
    int n = 0;
    while (!check(T_RBRACE) && !check(T_EOF)) {
        if (!key_expr()) break;
        consume(T_COLON, "expected ':' after the map key");
        expression();
        n++;
        if (!match(T_COMMA)) break;
    }
    consume(T_RBRACE, "expected '}' at the end of the map");
    if (n > 0xffff) error("too many map entries");
    op16(OP_MAP, n);
}

// ---------- ask: 에이전트 호출 ----------
//   ask(이름) -> 유형 /* 프롬프트 */
//   ask() -> 유형 /* ... */                                기본(처음 선언한) 에이전트. 괄호는 생략할 수 없다
//   ask(이름) /* ... */                                   유형을 생략하면 string
// 프롬프트는 주석 모양의 블록에 적는다. 코드가 아니라 글이며, 여러 줄을 쓸 수 있고
// 공통 들여쓰기는 걷어낸다. ${식}은 그 자리에 식의 값을 넣는다 (리스트와 맵은 JSON으로).
// 글자 그대로의 ${ 는 \$ 로, 블록을 닫지 않는 */ 는 \*/ 로 적는다.

/* 프롬프트의 앞뒤 빈 줄과 공통 들여쓰기를 걷어낸다. '\0'은 ${식}이 들어갈 자리 표시 */
static void prompt_dedent(Buf *raw, Buf *out) {
    const char *s = raw->p ? raw->p : "";
    int n = raw->len, i = 0, min = -1;
    bool inline_first = true;                   /* 첫 줄이 블록을 연 줄에서 시작하는지 */
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    for (;;) {
        int j = i;
        while (j < n && (s[j] == ' ' || s[j] == '\t' || s[j] == '\r')) j++;
        if (j < n && s[j] == '\n') { i = j + 1; inline_first = false; } else break;
    }
    for (int p = i, first = 1; p < n; first = 0) {
        int j = p;
        while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
        bool blank = j >= n || s[j] == '\n' || s[j] == '\r';
        if (!(first && inline_first) && !blank && (min < 0 || j - p < min)) min = j - p;
        while (j < n && s[j] != '\n') j++;
        p = j + 1;
    }
    if (min < 0) min = 0;
    for (int p = i, first = 1; p < n; first = 0) {
        int j = p, lim = (first && inline_first) ? n : p + min;
        while (j < n && j < lim && (s[j] == ' ' || s[j] == '\t')) j++;
        int e = j;
        while (e < n && s[e] != '\n') e++;
        buf_add(out, s + j, e - j);
        if (e < n) buf_add(out, "\n", 1);
        p = e + 1;
    }
}

/* 프롬프트 블록을 읽어 조각들을 스택에 올리는 코드를 만든다: 글, 식, 글, 식, ..., 글.
 * 들어올 때 P.cur는 여는 표시의 '/'이고 렉서는 그 뒤의 '*'에 있다. 조각 수를 돌려준다. */
#define PROMPT_EXPRS_MAX 120
static int prompt_body(void) {
    Token open = P.cur;
    Buf raw = {0}, text = {0};
    int consts[PROMPT_EXPRS_MAX + 1], n = 0;
    bool closed = false;

    L.cur++;                                    /* 여는 표시의 '*' */
    while (*L.cur) {
        char c = *L.cur;
        if (c == '\\' && (L.cur[1] == '$' || L.cur[1] == '*')) {
            buf_add(&raw, L.cur + 1, 1);
            L.cur += 2;
            continue;
        }
        if (c == '$' && L.cur[1] == '{') {
            if (n == PROMPT_EXPRS_MAX) { error_at(&open, "too many ${expr} in one prompt"); break; }
            consts[n] = make_const(NIL_V);      /* 글 조각 자리. 들여쓰기를 정리한 뒤 채운다 */
            op16(OP_CONST, consts[n++]);
            buf_add(&raw, "", 1);
            L.cur += 2;
            advance();
            expression();
            if (!check(T_RBRACE)) { error_cur("${expr} must be closed with '}'"); break; }
            continue;                           /* 렉서는 닫는 '}' 바로 뒤에 있다 */
        }
        if (c == '*' && L.cur[1] == '/') { L.cur += 2; closed = true; break; }
        if (c == '\n') L.line++;
        buf_add(&raw, &c, 1);
        L.cur++;
    }
    if (!closed) error_at(&open, "unterminated prompt block (expected '*/')");
    consts[n] = make_const(NIL_V);
    op16(OP_CONST, consts[n++]);

    prompt_dedent(&raw, &text);
    const char *p = text.p ? text.p : "", *end = p + text.len;
    bool empty = n == 1;
    for (int i = 0; i < n; i++) {               /* '\0'에서 잘라 자리마다 채운다 */
        const char *z = p;
        while (z < end && *z) z++;
        if (z > p) empty = false;
        chunk()->consts[consts[i]] = STR_V(str_new(p, (int)(z - p)));
        p = z < end ? z + 1 : end;
    }
    if (closed && n == 1 && empty) error_at(&open, "the prompt is empty");
    free(raw.p);
    free(text.p);

    if (closed) {                               /* 닫는 표시를 지난 것으로 하고 다음 토큰을 읽는다 */
        P.cur = (Token){T_SLASH, L.cur - 2, 2, L.line};
        advance();
    } else if (!*L.cur) {
        P.cur = (Token){T_EOF, L.cur, 0, L.line};
    }
    return 2 * n - 1;                           /* 글 n개 + 그 사이의 식 n-1개 */
}

static void agent_call(bool ca) {
    (void)ca;
    int idx = 0;
    if (!check(T_LPAREN)) {
        error("ask must be written with parentheses:  ask() or ask(name)");
        return;
    }
    advance();
    if (match(T_IDENT)) {
        idx = -1;
        for (int i = 0; i < nagents; i++)
            if ((int)strlen(agents[i].name) == P.prev.len && memcmp(agents[i].name, P.prev.start, P.prev.len) == 0) idx = i;
        if (idx < 0) {
            error("undeclared agent; declare it at the top of the file with 'agent name = kind'");
            idx = 0;
        }
    }
    consume(T_RPAREN, "expected an agent name and ')' after ask( (leave it empty for the default agent)");
    if (nagents == 0) error("no agent is declared; declare one at the top of the file, like 'agent claude'");

    Value ty = NIL_V;
    if (match(T_ARROW)) {
        ty = parse_type();
        Buf sb = {0};                           /* 에이전트가 돌려줄 수 있는 유형인지 미리 확인 */
        const char *e = type_schema(&sb, ty, 0);
        free(sb.p);
        if (e) error(e);
    }
    if (!check(T_SLASH) || *L.cur != '*' || L.cur != P.cur.start + 1) {
        error_cur("expected a prompt block:  ask(name) -> type /* prompt */");
        return;
    }
    emit_const(NATIVE_V(n_agent));
    emit_const(NUM_V(idx));
    if (ty.t == V_NIL) op(OP_NIL); else emit_const(ty);
    int nparts = prompt_body();
    op8(OP_CALL, 2 + nparts);
}

/* print(값, ...): 값들을 빈칸으로 띄워 한 줄에 출력한다. 결과 값은 nil.
 * 다른 함수 호출과 같이 반드시 괄호를 붙여야 한다 */
static void print_call(bool ca) {
    (void)ca;
    if (!check(T_LPAREN)) {
        error("print is a function; call it with parentheses: print(value, ...)");
        return;
    }
    advance();
    int n = 0;
    if (!check(T_RPAREN)) {
        do { expression(); n++; } while (match(T_COMMA));
    }
    consume(T_RPAREN, "expected ')' after print(");
    if (n > 255) error("too many arguments to print");
    op8(OP_PRINT, n);
}

/* 유형 이름이 식 자리에 나온 경우 */
/* 유형 이름이 식 자리에 나온 경우: 바로 뒤에 '('가 오면 변환 함수 호출이다. string(x), int(x), ...
 * 여기서는 함수 값만 올리고, 인자와 호출은 뒤따르는 '(' 처리(call)가 맡는다 */
static void type_call(bool ca) {
    (void)ca;
    static const struct { const char *name; NativeFn fn; } conv[] = {
        {"string", n_string}, {"number", n_number}, {"int", n_int},
        {"bool", n_bool}, {"list", n_list}, {"map", n_map},
    };
    Token t = P.prev;
    if (!check(T_LPAREN) || P.cur.line != t.line) {
        error("type names are reserved words and cannot be used as variables or values; to convert a value, call it with parentheses, like string(value)");
        return;
    }
    for (size_t i = 0; i < sizeof conv / sizeof conv[0]; i++)
        if ((int)strlen(conv[i].name) == t.len && memcmp(conv[i].name, t.start, t.len) == 0) {
            emit_const(NATIVE_V(conv[i].fn));
            return;
        }
    error("any has no conversion function (only string, number, int, bool, list, map)");
}

/* agent는 선언에만 쓴다. 식 자리에 나오면 ask로 쓰라고 알려 준다 */
static void agent_misuse(bool ca) {
    (void)ca;
    error("agent is only used to declare an agent; to call one, write ask:  ask(name) -> type /* prompt */");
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
    [T_ASK]      = {agent_call, NULL, PR_NONE},
    [T_PRINT]    = {print_call, NULL, PR_NONE},
    [T_TYPE]     = {type_call, NULL, PR_NONE},
    [T_AGENT]    = {agent_misuse, NULL, PR_NONE},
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
    if (!prefix) { error("expected an expression"); return; }
    bool can_assign = p <= PR_ASSIGN;
    prefix(can_assign);

    while (p <= rule(P.cur.type)->prec) {
        /* 세미콜론이 없으므로, 줄이 바뀐 뒤의 '(' 와 '[' 는 새 문장의 시작으로 본다 */
        if ((P.cur.type == T_LPAREN || P.cur.type == T_LBRACKET) && P.cur.line != P.prev.line) break;
        advance();
        rule(P.prev.type)->infix(can_assign);
    }
    if (can_assign && (match(T_EQ) || is_compound(P.cur.type))) error("invalid assignment target");
}

/* ---------- 문장(statement) ---------- */
static void block(void) {
    while (!check(T_RBRACE) && !check(T_EOF)) declaration();
    consume(T_RBRACE, "expected '}' at the end of the block");
}
static void body(void) {
    consume(T_LBRACE, "expected '{'");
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
    if (!l) { error(is_break ? "break cannot be used outside a loop" : "continue cannot be used outside a loop"); return; }
    emit_pops_above(l->depth);       /* 반복문 안에서 만든 지역 변수를 내린다 */
    int j = emit_jump(OP_JUMP);
    if (is_break) {
        if (l->nbreaks == 128) { error("too many break statements in one loop"); return; }
        l->breaks[l->nbreaks++] = j;
    } else {
        if (l->nconts == 128) { error("too many continue statements in one loop"); return; }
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
    consume_name("expected a loop variable name");
    Token var = P.prev;
    consume(T_IN, "expected 'in'");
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

/* free 이름[, 이름...]
 * 변수와 값의 연결을 끊는다. 그 값을 가리키는 곳이 더 없으면 다음 GC 때 메모리가 회수된다.
 *   지역 변수: 선언한 블록 안에서만 해제할 수 있고, 그 뒤에 쓰면 컴파일 오류
 *   전역 변수: 어디서든 해제할 수 있고, 그 뒤에 쓰면 실행 오류 */
static void free_stmt(void) {
    do {
        consume(T_IDENT, "expected a variable name after free");
        if (P.panic) return;
        Token name = P.prev;
        int slot = resolve_local(&name);
        if (P.panic) return;
        if (slot >= 0) {
            Local *l = &C->locals[slot];
            if (l->depth != C->depth) {
                error_at(&name, "a local variable can only be freed in the block where it was declared (not from an inner block)");
                return;
            }
            op(OP_NIL);
            op8(OP_SET_LOCAL_POP, slot);
            l->freed = true;
        } else {
            op16(OP_FREE_GLOBAL, global_slot(name.start, name.len));
        }
    } while (match(T_COMMA));
}

static void statement(void) {
    if (match(T_IF))            if_stmt();
    else if (match(T_WHILE))    while_stmt();
    else if (match(T_FOR))      for_stmt();
    else if (match(T_FREE))     free_stmt();
    else if (match(T_RETURN))   return_stmt();
    else if (match(T_BREAK))    break_stmt(true);
    else if (match(T_CONTINUE)) break_stmt(false);
    else if (match(T_LBRACE))   { begin_scope(); block(); end_scope(); }
    else                        expr_stmt();
}

static void let_decl(void) {
    consume_name("expected a variable name");
    Token name = P.prev;
    Value ty = UNDEF_V;
    if (match(T_COLON)) ty = parse_type();
    if (match(T_EQ)) expression(); else op(OP_NIL);
    if (ty.t != V_UNDEF) {
        char w[200];
        snprintf(w, sizeof w, "variable '%.*s'", name.len, name.start);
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

/* ---------- agent 선언 ----------
 *   agent claude                          이름과 종류가 같을 때
 *   agent 검토자 = claude {model: "sonnet", tools: ["Read", "Grep"]}
 *   agent 내것 = cli {cmd: "my-agent", args: ["--quiet"]}
 * 파일 맨 위(다른 문장보다 앞)에서만 선언할 수 있고, 처음 선언한 것이 기본 에이전트가 된다.
 * 옵션 값은 글자 그대로 적는다 (문자열, true/false, 문자열 리스트).
 *   공통: cmd, args, model, system, dir      claude 전용: tools, permission, bare */
static bool agents_open;            /* 아직 agent 선언을 받을 수 있는지 */

/* 'agent' 뒤에 이름이 오면 선언이다 (P.cur가 agent일 때 그 뒤를 엿본다).
 * 아니면 식으로 넘겨서, 호출은 ask로 쓰라는 오류가 나게 한다 */
static bool agent_is_decl(void) {
    const char *p = L.cur;
    while (*p == ' ' || *p == '\t') p++;
    return is_alpha(*p);
}

static void agent_option(Agent *a) {
    Token key = P.prev;
    const char *ks = key.start;
    int kn = key.len;
    if (key.type == T_STRING) { ks++; kn -= 2; }
#define KEY(w) (kn == (int)strlen(w) && memcmp(ks, w, kn) == 0)
    consume(T_COLON, "expected ':' after the option name");
    if (KEY("bare")) {
        if (match(T_TRUE)) a->bare = true;
        else if (match(T_FALSE)) a->bare = false;
        else error_cur("the bare option must be true or false");
        return;
    }
    if (KEY("tools") || KEY("args")) {
        bool tools = KEY("tools");
        Buf b = {0};
        consume(T_LBRACKET, "this option's value must be a list of strings, like [\"a\", \"b\"]");
        while (!check(T_RBRACKET) && !check(T_EOF)) {
            consume(T_STRING, "the list can only contain strings");
            no_interp();
            if (P.panic) break;
            char *t = unescape(P.prev, NULL);
            if (tools) {
                if (b.len) buf_add(&b, ",", 1);
                buf_str(&b, t);
                free(t);
            } else {
                a->args = xrealloc(a->args, (a->nargs + 1) * sizeof(char *));
                a->args[a->nargs++] = t;
            }
            if (!match(T_COMMA)) break;
        }
        consume(T_RBRACKET, "expected ']' at the end of the list");
        if (tools) { free(a->tools); a->tools = b.p; }
        return;
    }
    char **slot = KEY("model") ? &a->model : KEY("system") ? &a->system : KEY("cmd") ? &a->cmd :
                  KEY("dir") ? &a->dir : KEY("permission") ? &a->permission : NULL;
#undef KEY
    if (!slot) {
        error_at(&key, "unknown agent option (cmd, args, model, system, dir / claude only: tools, permission, bare)");
        return;
    }
    consume(T_STRING, "this option's value must be a string");
    if (P.panic) return;
    no_interp();
    free(*slot);
    *slot = unescape(P.prev, NULL);
}

static void agent_decl(void) {
    if (!agents_open) error("agent declarations must come at the top of the file, before any other statement");
    consume_name("expected an agent name");
    Token name = P.prev, kind = P.prev;
    if (match(T_EQ)) {
        consume(T_IDENT, "expected an agent kind after '=' (" AGENT_KIND_NAMES ")");
        kind = P.prev;
    }
    Agent a = {0};
    for (int i = 0; i < NAGENT_KINDS; i++)
        if ((int)strlen(agent_kinds[i].name) == kind.len && memcmp(agent_kinds[i].name, kind.start, kind.len) == 0)
            a.kind = &agent_kinds[i];
    if (!a.kind) {
        error_at(&kind, "unknown agent kind (" AGENT_KIND_NAMES "); to give it a different name, write 'agent name = kind'");
        return;
    }
    for (int i = 0; i < nagents; i++)
        if ((int)strlen(agents[i].name) == name.len && memcmp(agents[i].name, name.start, name.len) == 0)
            error_at(&name, "an agent with this name is already declared");

    if (check(T_LBRACE) && P.cur.line == P.prev.line) {      /* 옵션 */
        advance();
        while (!check(T_RBRACE) && !check(T_EOF)) {
            if (check(T_STRING)) { error_cur("option names are written without quotes (e.g. {model: \"...\"})"); break; }
            if (!match(T_IDENT)) { error_cur("expected an option name"); break; }
            agent_option(&a);
            if (P.panic || !match(T_COMMA)) break;
        }
        consume(T_RBRACE, "expected '}' at the end of the agent options");
    }

    if (!a.kind->claude && (a.permission || a.tools || a.bare))
        error_at(&name, "the tools, permission, and bare options can only be used with a claude agent");
    if (!a.kind->cmd && !a.cmd)
        error_at(&name, "a cli agent needs a program to run; set it with {cmd: \"program\"}");
    if (!a.kind->model_flag && a.model)
        error_at(&name, "a cli agent cannot use the model option; pass the model through args (e.g. args: [\"--model\", \"...\"])");
    if (nagents == AGENTS_MAX) { error_at(&name, "too many agents declared"); return; }
    a.name = xstrndup(name.start, name.len);
    agents[nagents++] = a;
}

static void fn_decl(void) {
    if (C->enclosing || C->depth > 0) error("functions can only be declared at the top level of the file");
    consume_name("expected a function name");
    Token name = P.prev;
    int g = global_slot(name.start, name.len);

    Compiler c;
    compiler_init(&c, name.start, name.len);
    begin_scope();
    consume(T_LPAREN, "expected '(' after the function name");
    if (!check(T_RPAREN)) {
        do {
            if (++C->fn->arity > 255) error_cur("too many parameters");
            consume_name("expected a parameter name");
            Token pn = P.prev;
            Value pt = UNDEF_V;
            if (match(T_COLON)) pt = parse_type();
            add_local_typed(pn, pt);
        } while (match(T_COMMA));
    }
    consume(T_RPAREN, "expected ')' after the parameters");
    if (match(T_ARROW)) C->ret_type = parse_type();

    /* 유형을 적은 매개변수는 함수에 들어올 때 검사 */
    for (int i = 1; i <= C->fn->arity && i < C->nlocals; i++) {
        Local *l = &C->locals[i];
        if (l->type.t == V_UNDEF) continue;
        char w[200];
        snprintf(w, sizeof w, "function '%.*s' parameter '%.*s'", name.len, name.start, l->name.len, l->name.start);
        emit_check_local(i, l->type, w);
    }

    consume(T_LBRACE, "a function body must start with '{'");
    block();
    Fn *f = compiler_end();

    emit_const(FN_V(f));
    op16(OP_DEF_GLOBAL, g);
}

static void synchronize(void) {
    P.panic = false;
    while (!check(T_EOF)) {
        switch (P.cur.type) {
        case T_FN: case T_LET: case T_IF: case T_WHILE: case T_FOR: case T_AGENT: case T_ASK: case T_FREE:
        case T_RETURN: case T_PRINT: case T_BREAK: case T_CONTINUE:
            return;
        default:
            advance();
        }
    }
}

static void declaration(void) {
    if (check(T_AGENT) && agent_is_decl()) {
        advance();
        agent_decl();
        if (P.panic) synchronize();
        return;
    }
    agents_open = false;
    if (match(T_FN))       fn_decl();
    else if (match(T_LET)) let_decl();
    else                   statement();
    if (P.panic) synchronize();
}

static Fn *compile(const char *src) {
    lex_init(src);
    C = NULL;
    Compiler c;
    compiler_init(&c, "<script>", (int)strlen("<script>"));
    P.had_error = P.panic = false;
    agents_open = true;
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
        printf("%04d  line %-4d %-17s", i, c->lines[i], op_names[o] + 3);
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
    Buf b = {0};
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    buf_str(&b, "Runtime error: ");
    buf_str(&b, msg);
    buf_str(&b, "\n");
    /* 호출 경로가 길면 안쪽 10개와 바깥쪽 3개만 보여준다 */
    for (int i = nframes - 1, k = 0; i >= 0; i--, k++) {
        char line[256];
        if (nframes > 13 && k == 10) {
            snprintf(line, sizeof line, "  ... (%d calls omitted)\n", nframes - 13);
            buf_str(&b, line);
        }
        if (nframes > 13 && k >= 10 && i >= 3) continue;
        Frame *f = &frames[i];
        int off = (int)(f->ip - f->fn->chunk.code) - 1;
        if (off < 0) off = 0;
        snprintf(line, sizeof line, "  [line %d] %s\n", f->fn->chunk.lines[off], f->fn->name);
        buf_str(&b, line);
    }
    fflush(stdout);                                 /* 오류보다 먼저 나온 출력이 앞에 보이게 */
    fwrite(b.p, 1, b.len, stderr);
    log_line(NULL, b.p, b.len - 1, true);       /* 끝의 줄바꿈은 log_line이 붙인다 */
    free(b.p);
}

/* 리스트 인덱스 확인. 문제가 있으면 오류 메시지, 없으면 NULL. 음수는 뒤에서부터 센다. */
static const char *list_index(List *l, Value k, int *out) {
    static char msg[200];
    if (k.t == V_STR) return "list index must be an integer";
    if (k.t != V_NUM || k.as.n != floor(k.as.n)) return "list index must be an integer";
    double d = k.as.n;
    if (d < 0) d += l->count;
    if (d < 0 || d >= l->count) {
        snprintf(msg, sizeof msg, "cannot assign past the end of a list: index %.0f (length %d); to append, use xs.push(value)", k.as.n, l->count);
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
    runtime_error("Type error: %s must be %s. Got: %.80s (%s)",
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
#define ARITH(op) do { NEED_NUMS("arithmetic requires numbers"); \
                       sp[-2].as.n = sp[-2].as.n op sp[-1].as.n; sp--; } while (0)
#define CMP(op)   do { NEED_NUMS("comparison requires numbers"); \
                       sp[-2] = BOOL_V(sp[-2].as.n op sp[-1].as.n); sp--; } while (0)
#define ARITH_K(op) do { double k = K[READ16()].as.n; \
                         if (TOP(0).t != V_NUM) ERR("arithmetic requires numbers"); \
                         sp[-1].as.n = sp[-1].as.n op k; } while (0)
#define CMP_K(op)   do { double k = K[READ16()].as.n; \
                         if (TOP(0).t != V_NUM) ERR("comparison requires numbers"); \
                         sp[-1] = BOOL_V(sp[-1].as.n op k); } while (0)
#define JCMP(op)    do { uint16_t d = READ16(); NEED_NUMS("comparison requires numbers"); \
                         bool r = sp[-2].as.n op sp[-1].as.n; sp -= 2; if (!r) ip += d; } while (0)
#define JCMP_K(op)  do { double k = K[READ16()].as.n; uint16_t d = READ16(); \
                         if (TOP(0).t != V_NUM) ERR("comparison requires numbers"); \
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
        if (G[g].t == V_UNDEF) {
            if (!gfreed[g] && find_method(gnames[g], (int)strlen(gnames[g])) >= 0)
                ERR("'%s' is a method; call it as target.%s(...)", gnames[g], gnames[g]);
            ERR(gfreed[g] ? "variable '%s' was released with free" : "undefined variable '%s'", gnames[g]);
        }
        PUSH(G[g]);
        NEXT();
    }
    CASE(OP_SET_GLOBAL) {
        uint16_t g = READ16();
        if (G[g].t == V_UNDEF) ERR(gfreed[g] ? "variable '%s' was released with free (declare it again with let to reuse it)"
                                             : "undefined variable '%s' (declare it with let first)", gnames[g]);
        G[g] = TOP(0);
        NEXT();
    }
    CASE(OP_SET_GLOBAL_POP) {
        uint16_t g = READ16();
        if (G[g].t == V_UNDEF) ERR(gfreed[g] ? "variable '%s' was released with free (declare it again with let to reuse it)"
                                             : "undefined variable '%s' (declare it with let first)", gnames[g]);
        G[g] = POP();
        NEXT();
    }
    CASE(OP_DEF_GLOBAL) { uint16_t g = READ16(); G[g] = POP(); gfreed[g] = 0; NEXT(); }
    CASE(OP_FREE_GLOBAL) {
        uint16_t g = READ16();
        if (G[g].t == V_UNDEF) ERR(gfreed[g] ? "variable '%s' was already released with free" : "undefined variable '%s'", gnames[g]);
        if (G[g].t == V_FN || G[g].t == V_NATIVE) ERR("function '%s' cannot be freed", gnames[g]);
        G[g] = UNDEF_V;
        gfreed[g] = 1;
        NEXT();
    }

    CASE(OP_ADD) {
        Value a = TOP(1), b = TOP(0);
        if (a.t == V_NUM && b.t == V_NUM) { sp[-2].as.n += b.as.n; sp--; }
        else if (a.t == V_STR || b.t == V_STR) {
            SYNC();
            Str *r = concat(a, b);
            sp--;
            sp[-1] = STR_V(r);
        }
        else if (a.t == V_LIST || b.t == V_LIST) ERR("'+' cannot be used on lists; to append, use xs.push(value) or xs.push(list)");
        else if (a.t == V_MAP || b.t == V_MAP) ERR("'+' cannot be used on maps; to set a value use m[key] = value, to merge maps use m.push(map)");
        else ERR("'+' can only be used between numbers, or with a string");
        NEXT();
    }
    CASE(OP_SUB) ARITH(-); NEXT();
    CASE(OP_MUL) ARITH(*); NEXT();
    CASE(OP_DIV) ARITH(/); NEXT();
    CASE(OP_MOD) {
        NEED_NUMS("arithmetic requires numbers");
        sp[-2].as.n = fmod(sp[-2].as.n, sp[-1].as.n);
        sp--;
        NEXT();
    }
    CASE(OP_NEG) {
        if (TOP(0).t != V_NUM) ERR("'-' requires a number");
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
            if (x.t != V_STR) ERR("only a string can be searched for inside a string");
            r = str_find(c.as.s, x.as.s->chars, x.as.s->len, 0) >= 0;
        } else {
            ERR("the right side of 'in' must be a list, map, or string");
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
        else if (TOP(0).t == V_LIST) ERR("'+' cannot be used on lists; to append, use xs.push(value) or xs.push(list)");
        else if (TOP(0).t == V_MAP) ERR("'+' cannot be used on maps; to set a value use m[key] = value, to merge maps use m.push(map)");
        else ERR("'+' can only be used between numbers, or with a string");
        NEXT();
    }
    CASE(OP_SUB_K) ARITH_K(-); NEXT();
    CASE(OP_MUL_K) ARITH_K(*); NEXT();
    CASE(OP_DIV_K) ARITH_K(/); NEXT();
    CASE(OP_MOD_K) {
        double k = K[READ16()].as.n;
        if (TOP(0).t != V_NUM) ERR("arithmetic requires numbers");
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
        if (v[0].t != V_NUM || v[1].t != V_NUM) ERR("a for range requires numbers");
        if (!(v[0].as.n < v[1].as.n)) ip += d;
        NEXT();
    }
    CASE(OP_FOR_STEP) {
        uint8_t s = READ8();
        uint16_t d = READ16();
        Value *v = &slots[s];
        if (v[0].t != V_NUM) ERR("a non-number value was assigned to the loop variable");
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
            ERR("for ... in only accepts a list, map, string, or range (a..b)");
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
            if (!valid_key(base[2 * i])) ERR("map keys can only be strings, numbers, or booleans");
            if (reserved_key_value(base[2 * i])) ERR(RESERVED_KEY_MSG, base[2 * i].as.s->chars);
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
            if (k.t == V_NUM && k.as.n == floor(k.as.n) &&
                (k.as.n >= o.as.l->count || k.as.n < -(double)o.as.l->count)) {
                /* 없는 자리는 nil (맵의 없는 키와 같다). 쓰기는 여전히 오류 */
            } else {
                const char *e = list_index(o.as.l, k, &i);
                if (e) ERR("%s", e);
                r = o.as.l->items[i];
            }
        } else if (o.t == V_MAP) {
            if (!valid_key(k)) ERR("map keys can only be strings, numbers, or booleans");
            map_get(o.as.m, k, &r);                 /* 없는 키는 nil */
        } else if (o.t == V_STR) {
            ERR("strings cannot be indexed (use for ch in text)");
        } else {
            ERR("this value cannot be indexed");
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
            if (!valid_key(k)) ERR("map keys can only be strings, numbers, or booleans");
            if (reserved_key_value(k)) ERR(RESERVED_KEY_MSG, k.as.s->chars);
            map_set(o.as.m, k, v);
        } else {
            ERR("this value does not support index assignment");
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
                ERR("%s(): expected %d argument(s) but got %d", f->name, f->arity, argc);
            if (nframes == FRAMES_MAX || sp + FRAME_ROOM > stack + STACK_MAX)
                ERR("call depth is too deep (stack overflow)");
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
            ERR("only functions can be called");
        }
        NEXT();
    }
    /* 메서드 호출 xs.push(v): 스택에는 [대상] [인자...] [내장 함수]가 있다 */
    CASE(OP_INVOKE) {
        int argc = READ8();
        Value callee = POP();
        Value r = NIL_V;
        SYNC();
        if (!callee.as.nat(argc + 1, sp - argc - 1, &r)) ERR("%s", nerr_msg);
        sp -= argc + 1;
        PUSH(r);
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
        Buf line = {0};
        for (int i = n; i > 0; i--) {
            buf_value(&line, sp[-i], false, 0);
            if (i > 1) buf_add(&line, " ", 1);
        }
        if (line.len) fwrite(line.p, 1, line.len, stdout);
        putchar('\n');
        log_line(NULL, line.p, line.len, false);
        free(line.p);
        sp -= n;
        PUSH(NIL_V);                            /* print(...)는 식이므로 결과 값 nil을 남긴다 */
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
    do { if (argc != (n)) return nerr("%s(): expected %d argument(s) but got %d", name, n, argc); } while (0)

static bool n_clock(int argc, Value *a, Value *out) {
    (void)a;
    NEED_ARGS("clock", 0);
    *out = NUM_V((double)clock() / CLOCKS_PER_SEC);
    return true;
}
static bool n_sqrt(int argc, Value *a, Value *out) {
    NEED_ARGS("sqrt", 1);
    if (a[0].t != V_NUM) return nerr("sqrt(): requires a number");
    *out = NUM_V(sqrt(a[0].as.n));
    return true;
}
static bool n_floor(int argc, Value *a, Value *out) {
    NEED_ARGS("floor", 1);
    if (a[0].t != V_NUM) return nerr("floor(): requires a number");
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
    default:     return nerr("len(): only accepts a string, list, or map");
    }
}
/* ---------- 리스트와 맵의 메서드 ----------
 * 리스트와 맵은 연산자(+, -)가 아니라 메서드로만 바꾼다. 대상.이름(인자) 형태로만 부른다.
 * 같은 이름은 리스트와 맵에서 같은 일을 한다.
 *   xs.push(값)         뒤에 더하기. 값이 리스트면 그 원소들을 뒤에 잇는다
 *                       (리스트 자체를 원소 하나로 넣으려면 한 번 더 감싼다: xs.push([[1, 2]]))
 *   m.push(맵)          맵을 합친다 (같은 키는 뒤 맵의 값). 키:값 하나는 m[키] = 값으로 넣는다
 *   xs.remove(값)       그 값과 같은 원소를 모두 뺀다.  xs.remove([값, ...])는 여러 값을 뺀다
 *   m.remove(키)        키로 키:값 삭제.  m.remove([키, ...])는 여러 개 삭제
 *                       없는 값/키, 키가 될 수 없는 값(nil 등)은 그냥 넘어간다
 *   xs.sort()           값으로 정렬.  m.sort()는 키로 정렬
 *   m.sort_by_value()   값으로 정렬 (리스트에서는 sort()와 같다)
 *   xs.shift()          앞에서 빼기 (뺀 값을 돌려준다. 빈 리스트면 nil). 리스트만
 *   xs.pop()            뒤에서 빼기 (뺀 값을 돌려준다. 빈 리스트면 nil). 리스트만
 * shift, pop을 뺀 나머지는 바꾼 리스트/맵을 돌려주므로 이어 쓸 수 있다: m.push({"a": 1}).remove("b")
 * 인자 개수는 컴파일할 때 검사한다. a[0]이 점 앞의 대상이다 */
static bool n_push(int argc, Value *a, Value *out) {
    (void)argc;
    if (a[0].t == V_MAP) {                          /* 맵.push(맵): 맵을 합친다. 같은 키는 뒤 맵의 값 */
        if (a[1].t != V_MAP) return nerr("push(): only a map can be added to a map; to add a single key and value, use m[key] = value");
        Map *dst = a[0].as.m, *src = a[1].as.m;
        if (dst != src)
            for (int i = 0; i < src->count; i++)
                if (src->entries[i].key.t != V_UNDEF) map_set(dst, src->entries[i].key, src->entries[i].val);
        *out = a[0];
        return true;
    }
    if (a[0].t != V_LIST) return nerr("push(): can only be used on a list or map");
    List *dst = a[0].as.l;
    if (a[1].t == V_LIST) {                         /* 리스트를 주면 그 원소들을 뒤에 잇는다 */
        List *src = a[1].as.l;
        int n = src->count;                         /* xs.push(xs)여도 끝나도록 개수를 먼저 잡는다 */
        list_reserve(dst, dst->count + n);
        for (int i = 0; i < n; i++) list_push(dst, src->items[i]);
    } else {
        list_push(dst, a[1]);
    }
    *out = a[0];
    return true;
}
static bool n_pop(int argc, Value *a, Value *out) {
    (void)argc;
    if (a[0].t != V_LIST) return nerr("pop(): can only be used on a list");
    if (a[0].as.l->count == 0) { *out = NIL_V; return true; }   /* 빈 리스트면 nil */
    *out = a[0].as.l->items[--a[0].as.l->count];
    return true;
}
static bool n_shift(int argc, Value *a, Value *out) {
    (void)argc;
    if (a[0].t != V_LIST) return nerr("shift(): can only be used on a list");
    List *l = a[0].as.l;
    if (l->count == 0) { *out = NIL_V; return true; }           /* 빈 리스트면 nil */
    *out = l->items[0];
    memmove(&l->items[0], &l->items[1], sizeof(Value) * (l->count - 1));
    l->count--;
    return true;
}
static bool n_remove(int argc, Value *a, Value *out) {
    (void)argc;
    if (a[0].t == V_LIST) {                         /* 리스트: 그 값과 같은 원소를 모두 뺀다 */
        List *l = a[0].as.l;
        int j = 0;
        if (a[1].t == V_LIST && a[1].as.l == l) { l->count = 0; *out = a[0]; return true; }
        for (int i = 0; i < l->count; i++) {
            bool hit = false;
            if (a[1].t == V_LIST) {                 /* 리스트를 주면 그 안의 값들을 모두 뺀다 */
                List *vs = a[1].as.l;
                for (int k = 0; k < vs->count && !hit; k++) hit = values_equal(l->items[i], vs->items[k]);
            } else {
                hit = values_equal(l->items[i], a[1]);
            }
            if (!hit) l->items[j++] = l->items[i];
        }
        l->count = j;
        *out = a[0];
        return true;
    }
    if (a[0].t != V_MAP) return nerr("remove(): can only be used on a list or map");
    if (a[1].t == V_LIST) {
        List *ks = a[1].as.l;
        for (int i = 0; i < ks->count; i++)             /* 키가 될 수 없는 값은 없는 키처럼 그냥 넘어간다 */
            if (valid_key(ks->items[i])) map_remove(a[0].as.m, ks->items[i]);
    } else if (valid_key(a[1])) {                       /* nil처럼 키가 될 수 없는 값도 그냥 넘어간다 */
        map_remove(a[0].as.m, a[1]);
    }
    *out = a[0];
    return true;
}

/* 정렬 순서: 불리언(false, true) < 숫자(작은 것부터) < 문자열(글자 순) < 그 밖의 값.
 * 그 밖의 값(nil, 리스트, 맵, 함수)은 맨 뒤에 원래 순서대로 모인다 */
static int sort_rank(Value v) { return v.t == V_BOOL ? 0 : v.t == V_NUM ? 1 : v.t == V_STR ? 2 : 3; }
static int sort_cmp(Value x, Value y) {
    int rx = sort_rank(x), ry = sort_rank(y);
    if (rx != ry) return rx < ry ? -1 : 1;
    if (x.t == V_BOOL) return (int)x.as.b - (int)y.as.b;
    if (x.t == V_NUM) return x.as.n < y.as.n ? -1 : x.as.n > y.as.n ? 1 : 0;
    if (x.t != V_STR) return 0;                     /* nil, 리스트, 맵, 함수: 서로 순서를 따지지 않는다 */
    int n = x.as.s->len < y.as.s->len ? x.as.s->len : y.as.s->len;
    int c = memcmp(x.as.s->chars, y.as.s->chars, n);
    return c ? c : x.as.s->len - y.as.s->len;
}
/* 병합 정렬: 같은 값끼리는 원래 순서를 지킨다 */
static void sort_entries(Entry *es, Entry *tmp, int n, bool by_val) {
    if (n < 2) return;
    int h = n / 2;
    sort_entries(es, tmp, h, by_val);
    sort_entries(es + h, tmp, n - h, by_val);
    int i = 0, j = h, k = 0;
    while (i < h && j < n) {
        int c = by_val ? sort_cmp(es[i].val, es[j].val) : sort_cmp(es[i].key, es[j].key);
        tmp[k++] = c <= 0 ? es[i++] : es[j++];
    }
    while (i < h) tmp[k++] = es[i++];
    while (j < n) tmp[k++] = es[j++];
    memcpy(es, tmp, sizeof(Entry) * n);
}
/* 리스트나 맵을 그 자리에서 정렬하고 그것을 돌려준다 */
static bool sort_map(const char *fname, Value v, bool by_val, Value *out) {
    *out = v;
    if (v.t == V_LIST) {                            /* 리스트는 언제나 값으로 정렬한다 */
        List *l = v.as.l;
        if (l->count < 2) return true;
        Entry *es = malloc(sizeof(Entry) * l->count * 2);
        if (!es) return nerr("%s(): out of memory", fname);
        for (int i = 0; i < l->count; i++) es[i] = (Entry){l->items[i], NIL_V};
        sort_entries(es, es + l->count, l->count, false);
        for (int i = 0; i < l->count; i++) l->items[i] = es[i].key;
        free(es);
        return true;
    }
    if (v.t != V_MAP) return nerr("%s(): can only be used on a list or map", fname);
    Map *m = v.as.m;
    if (m->live < 2) return true;
    Entry *es = malloc(sizeof(Entry) * m->live * 2);
    if (!es) return nerr("%s(): out of memory", fname);
    int n = 0;
    for (int i = 0; i < m->count; i++)
        if (m->entries[i].key.t != V_UNDEF) es[n++] = m->entries[i];
    sort_entries(es, es + n, n, by_val);
    memcpy(m->entries, es, sizeof(Entry) * n);      /* 지운 칸 없이 앞에서부터 다시 채우고 */
    m->count = n;
    free(es);
    map_rebuild(m);                                 /* 칸 번호가 바뀌었으니 index를 다시 만든다 */
    return true;
}
static bool n_sort(int argc, Value *a, Value *out) { (void)argc; return sort_map("sort", a[0], false, out); }
static bool n_sort_by_value(int argc, Value *a, Value *out) { (void)argc; return sort_map("sort_by_value", a[0], true, out); }

static bool n_type(int argc, Value *a, Value *out) {
    NEED_ARGS("type", 1);
    const char *n = value_type_name(a[0]);
    *out = STR_V(str_new(n, (int)strlen(n)));
    return true;
}
/* ---------- 유형 변환 함수 ----------
 * 유형 이름을 함수처럼 부르면 값을 그 유형으로 바꾼다. 바꿀 수 없는 종류의 값이면 오류.
 *   string(값)             값을 글자로            string(29) → "29"
 *   string(리스트, 구분자)  원소를 구분자로 이어서   string(["a", "b"], ", ") → "a, b"
 *   number(값)             숫자로. 숫자로 읽을 수 없는 문자열이면 nil
 *   int(값)                정수로 (소수점 아래는 버림). 읽을 수 없는 문자열이면 nil
 *   bool(값)               nil과 false는 false, 나머지는 true
 *   list(값)               리스트는 복사, 문자열은 글자들, 맵은 키들
 *   map(값)                맵은 복사, [[키, 값], ...] 리스트는 맵으로 */
static bool n_string(int argc, Value *a, Value *out) {
    if (argc != 1 && argc != 2) return nerr("string(): must be called as string(value) or string(list, separator)");
    Buf b = {0};
    if (argc == 2) {
        if (a[0].t != V_LIST || a[1].t != V_STR) return nerr("string(): with two arguments, it must be called as string(list, separator)");
        for (int i = 0; i < a[0].as.l->count; i++) {
            if (i) buf_add(&b, a[1].as.s->chars, a[1].as.s->len);
            buf_value(&b, a[0].as.l->items[i], false, 0);
        }
    } else {
        if (a[0].t == V_STR) { *out = a[0]; return true; }
        buf_value(&b, a[0], false, 0);
    }
    *out = STR_V(str_new(b.p ? b.p : "", b.len));
    free(b.p);
    return true;
}

/* number()와 int()의 공통 부분. 바꿀 수 없는 종류면 false(오류), 읽을 수 없는 문자열이면 *out = nil */
static bool to_number(const char *fname, Value v, Value *out) {
    *out = NIL_V;
    switch (v.t) {
    case V_NUM:  *out = v; return true;
    case V_BOOL: *out = NUM_V(v.as.b ? 1 : 0); return true;
    case V_NIL:  return true;
    case V_STR: {
        const char *s = v.as.s->chars;
        char *end;
        while (isspace((unsigned char)*s)) s++;
        const char *d0 = (*s == '-' || *s == '+') ? s + 1 : s;
        if (!(isdigit((unsigned char)*d0) || (*d0 == '.' && isdigit((unsigned char)d0[1]))))
            return true;                        /* inf, nan 같은 것은 숫자로 보지 않는다 */
        if (d0[0] == '0' && (d0[1] == 'x' || d0[1] == 'X')) return true;
        double d = strtod(s, &end);
        while (isspace((unsigned char)*end)) end++;
        if (*end == '\0' && d - d == 0) *out = NUM_V(d);
        return true;
    }
    default:
        return nerr("%s(): cannot convert a %s value to a number", fname, value_type_name(v));
    }
}
static bool n_number(int argc, Value *a, Value *out) {
    NEED_ARGS("number", 1);
    return to_number("number", a[0], out);
}
static bool n_int(int argc, Value *a, Value *out) {
    NEED_ARGS("int", 1);
    if (!to_number("int", a[0], out)) return false;
    if (out->t == V_NUM) out->as.n = trunc(out->as.n);
    return true;
}
static bool n_bool(int argc, Value *a, Value *out) {
    NEED_ARGS("bool", 1);
    *out = BOOL_V(!(a[0].t == V_NIL || (a[0].t == V_BOOL && !a[0].as.b)));
    return true;
}
static bool n_list(int argc, Value *a, Value *out) {
    NEED_ARGS("list", 1);
    if (a[0].t != V_LIST && a[0].t != V_MAP && a[0].t != V_STR)
        return nerr("list(): cannot convert a %s value to a list (only a list, string, or map)", value_type_name(a[0]));
    List *l = list_new();                       /* a[0]은 스택에 있으므로 GC로부터 안전 */
    if (a[0].t == V_LIST) {
        List *src = a[0].as.l;
        list_reserve(l, src->count);
        for (int i = 0; i < src->count; i++) list_push(l, src->items[i]);
    } else if (a[0].t == V_MAP) {
        Map *m = a[0].as.m;
        list_reserve(l, m->live);
        for (int i = 0; i < m->count; i++)
            if (m->entries[i].key.t != V_UNDEF) list_push(l, m->entries[i].key);
    } else {
        Str *s = a[0].as.s;
        tmp_push(LIST_V(l));                    /* 글자 문자열을 만드는 동안 리스트를 보호 */
        for (int i = 0; i < s->len;) {
            int n = utf8_len((uint8_t)s->chars[i]);
            if (i + n > s->len) n = s->len - i;
            Str *piece = str_new(s->chars + i, n);
            list_push(l, STR_V(piece));
            i += n;
        }
        tmp_pop();
    }
    *out = LIST_V(l);
    return true;
}
static bool n_map(int argc, Value *a, Value *out) {
    NEED_ARGS("map", 1);
    if (a[0].t != V_MAP && a[0].t != V_LIST)
        return nerr("map(): cannot convert a %s value to a map (only a map or a [[key, value], ...] list)", value_type_name(a[0]));
    Map *m = map_new();
    if (a[0].t == V_MAP) {
        Map *src = a[0].as.m;
        for (int i = 0; i < src->count; i++)
            if (src->entries[i].key.t != V_UNDEF) map_set(m, src->entries[i].key, src->entries[i].val);
    } else {
        List *src = a[0].as.l;
        for (int i = 0; i < src->count; i++) {
            Value pair = src->items[i];
            if (pair.t != V_LIST || pair.as.l->count != 2)
                return nerr("map(): list elements must be [key, value] pairs (the element at position %d is not)", i);
            Value k = pair.as.l->items[0];
            if (!valid_key(k)) return nerr("map(): map keys can only be strings, numbers, or booleans");
            if (reserved_key_value(k)) return nerr("map(): " RESERVED_KEY_MSG, k.as.s->chars);
            map_set(m, k, pair.as.l->items[1]);
        }
    }
    *out = MAP_V(m);
    return true;
}

/* split(문자열, 구분자). 구분자가 ""이면 글자 하나씩 나눈다 */

static bool n_split(int argc, Value *a, Value *out) {
    NEED_ARGS("split", 2);
    if (a[0].t != V_STR || a[1].t != V_STR) return nerr("split(): must be called as split(text, separator)");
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
    if (argc > 1) return nerr("input(): takes 0 or 1 argument");
    if (argc == 1) { print_value(a[0]); fflush(stdout); }
    Buf b = {0};
    int c;
    while ((c = getchar()) != EOF) {                /* 입력이 끝났으면(EOF) 빈 문자열. 언제나 문자열을 돌려준다 */
        if (c == '\n') break;
        char ch = (char)c;
        buf_add(&b, &ch, 1);
    }
    if (b.len && b.p[b.len - 1] == '\r') b.len--;
    {                                               /* 로그: 화면처럼 안내 글 바로 뒤에 입력받은 글 */
        Buf l = {0};
        if (argc == 1) buf_value(&l, a[0], false, 0);
        buf_add(&l, b.p ? b.p : "", b.len);
        log_line(NULL, l.p, l.len, true);
        free(l.p);
    }
    *out = STR_V(str_new(b.p ? b.p : "", b.len));
    free(b.p);
    return true;
}

/* args(): 실행할 때 스크립트 이름 뒤에 적은 인자들을 문자열 리스트로 돌려준다.
 *   ./myna 스크립트.myn 가 나 3   →   args() == ["가", "나", "3"] */
static int script_argc;
static char **script_argv;
static bool n_args(int argc, Value *a, Value *out) {
    (void)a;
    NEED_ARGS("args", 0);
    List *l = list_new();
    tmp_push(LIST_V(l));                            /* 문자열을 만드는 동안 리스트를 보호 */
    for (int i = 0; i < script_argc; i++) {
        Str *s = str_new(script_argv[i], (int)strlen(script_argv[i]));
        list_push(l, STR_V(s));
    }
    tmp_pop();
    *out = LIST_V(l);
    return true;
}

/* log(값, ...): 로그 파일에 "값 값 ..." 한 줄을 남긴다. 화면에는 나오지 않는다 */
static bool n_log(int argc, Value *a, Value *out) {
    if (!log_open()) return nerr("log(): cannot open log file '%s'", log_path ? log_path : "");
    Buf b = {0};
    for (int i = 0; i < argc; i++) {
        if (i) buf_add(&b, " ", 1);
        buf_value(&b, a[i], false, 0);
    }
    log_line(NULL, b.p, b.len, true);
    free(b.p);
    *out = NIL_V;
    return true;
}

/* sleep(초): 그 시간만큼 멈춘다. 소수도 된다: sleep(0.5) */
static bool n_sleep(int argc, Value *a, Value *out) {
    NEED_ARGS("sleep", 1);
    if (a[0].t != V_NUM || !(a[0].as.n >= 0) || a[0].as.n > 1e9) return nerr("sleep(): requires a number of seconds, 0 or greater");
    fflush(stdout);                                 /* 멈추기 전에 지금까지의 출력을 내보낸다 */
    struct timespec ts;
    ts.tv_sec = (time_t)a[0].as.n;
    ts.tv_nsec = (long)((a[0].as.n - (double)ts.tv_sec) * 1e9);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
    *out = NIL_V;
    return true;
}

/* gc(): 지금 바로 가비지 컬렉션을 실행하고, 해제한 바이트 수를 돌려준다.
 * 인자와 실행 중인 값은 모두 스택에 있으므로(호출 전에 SYNC) 여기서 수집해도 안전하다. */
static bool n_gc(int argc, Value *a, Value *out) {
    (void)a;
    NEED_ARGS("gc", 0);
    size_t before = bytes_alloc;
    collect();
    *out = NUM_V((double)(before - bytes_alloc));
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
    if (a[0].t != V_STR) return nerr("from_json(): requires a string");
    const char *e;
    if (!json_decode(a[0].as.s->chars, a[0].as.s->len, out, &e)) return nerr("from_json(): %s", e);
    return true;
}

/* ---------- AI 에이전트 호출 ----------
 * ask 호출은 n_agent(에이전트 번호, 유형, 프롬프트 조각...) 호출로 컴파일된다.
 * 유형이 없거나 string이면 답을 문자열 그대로 돌려주고, 그 밖에는 유형을 JSON Schema로 바꿔
 * 에이전트에 넘긴 뒤 돌아온 값이 유형과 맞는지 한 번 더 검사한다.
 * 에이전트는 모두 명령줄 프로그램으로 실행한다. 셸을 거치지 않으므로 프롬프트에 어떤 글자가 있어도 안전하다. */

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
        if (infd < 0) return "cannot create a temporary file";
        unlink(inpath);
        for (int done = 0; done < inlen;) {
            ssize_t w = write(infd, in + done, inlen - done);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { close(infd); return "cannot write to the temporary file"; }
            done += (int)w;
        }
        lseek(infd, 0, SEEK_SET);
    }
    errfd = mkstemp(errpath);
    if (errfd < 0) { if (infd >= 0) close(infd); return "cannot create a temporary file"; }
    unlink(errpath);
    if (pipe(pfd) != 0) { close(errfd); if (infd >= 0) close(infd); return "cannot create a pipe"; }

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]); close(pfd[1]); close(errfd);
        if (infd >= 0) close(infd);
        return "cannot create a process";
    }
    if (pid == 0) {                             /* 자식 */
        int fd0 = infd >= 0 ? infd : open("/dev/null", O_RDONLY);
        if (fd0 >= 0) dup2(fd0, 0);
        dup2(pfd[1], 1);
        dup2(errfd, 2);
        close(pfd[0]);
        close(pfd[1]);
        if (dir && chdir(dir) != 0) {
            fprintf(stderr, "cannot change to the working directory: %s\n", dir);
            _exit(126);
        }
        execvp(argv[0], argv);
        fprintf(stderr, "cannot run: %s (%s)\n", argv[0], strerror(errno));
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

/* 유형을 지정한 호출의 결과 확인. v는 {"value": 결과} 또는 결과 그 자체 */
/* 값 안 어딘가에 예약어와 같은 맵 키가 있으면 그 키를 돌려준다 */
static const char *find_reserved_key(Value v, int depth) {
    if (depth > 200) return NULL;
    if (v.t == V_LIST) {
        for (int i = 0; i < v.as.l->count; i++) {
            const char *r = find_reserved_key(v.as.l->items[i], depth + 1);
            if (r) return r;
        }
    } else if (v.t == V_MAP) {
        Map *m = v.as.m;
        for (int i = 0; i < m->count; i++) {
            if (m->entries[i].key.t == V_UNDEF) continue;
            if (reserved_key_value(m->entries[i].key)) return m->entries[i].key.as.s->chars;
            const char *r = find_reserved_key(m->entries[i].val, depth + 1);
            if (r) return r;
        }
    }
    return NULL;
}

static bool agent_typed_inner(Value v, Value spec, Value *out);
static bool agent_typed(Value v, Value spec, Value *out) {
    if (!agent_typed_inner(v, spec, out)) return false;
    const char *r = find_reserved_key(*out, 0);
    if (r) return nerr("the agent's answer contains the map key '%s', which is a reserved word; reserved words cannot be used as map keys", r);
    return true;
}
static bool agent_typed_inner(Value v, Value spec, Value *out) {
    Value inner;
    if (v.t == V_MAP && map_get_cstr(v.as.m, "value", &inner)) {
        if (type_matches(inner, spec)) { *out = inner; return true; }
        if (!type_matches(v, spec)) v = inner;      /* 오류 메시지에는 알맹이를 보여 준다 */
    }
    if (type_matches(v, spec)) { *out = v; return true; }
    Buf jb = {0};
    buf_json(&jb, v, 0);
    nerr("the result does not match the specified type: %.400s", jb.p ? jb.p : "");
    free(jb.p);
    return false;
}

/* 실행 인자의 앞부분: 실행 파일, 종류별 고정 인자, 옵션 args, 모델 */
static void agent_args(const Agent *ag, Args *args, char **exe_abs) {
    const char *exe = ag->cmd ? ag->cmd : ag->kind->cmd;
    /* 상대 경로(./x, dir/x)는 작업 폴더를 옮기기 전에 절대 경로로 바꿔 둔다 */
    if (strchr(exe, '/') && exe[0] != '/') {
        *exe_abs = realpath(exe, NULL);
        if (*exe_abs) exe = *exe_abs;
    }
    args_add(args, exe);
    for (int i = 0; i < 3 && ag->kind->pre[i]; i++) args_add(args, ag->kind->pre[i]);
}
static void agent_args_end(const Agent *ag, Args *args, const char *prompt) {
    for (int i = 0; i < ag->nargs; i++) args_add(args, ag->args[i]);
    if (ag->model) { args_add(args, ag->kind->model_flag); args_add(args, ag->model); }
    if (ag->kind->prompt_flag) args_add(args, ag->kind->prompt_flag);
    args_add(args, prompt);
}

static void trim_end(Buf *b) {
    while (b->len && strchr(" \t\r\n", b->p[b->len - 1])) b->p[--b->len] = '\0';
}

/* ----- Claude Code: 결과를 JSON으로 받고, 유형은 --json-schema로 넘긴다 ----- */
static bool agent_claude(const Agent *ag, Buf *prompt, Value spec, bool text_mode, const char *schema, Value *out) {
    bool ok = false;
    Buf so = {0}, se = {0};
    Args args = {0};
    char *exe_abs = NULL;

    agent_args(ag, &args, &exe_abs);
    args_add(&args, "-p");
    args_add(&args, "--output-format");
    args_add(&args, "json");
    args_add(&args, "--no-session-persistence");
    if (!text_mode) { args_add(&args, "--json-schema"); args_add(&args, schema); }
    if (ag->bare) args_add(&args, "--bare");
    if (ag->tools && *ag->tools) { args_add(&args, "--allowedTools"); args_add(&args, ag->tools); }
    if (ag->system)     { args_add(&args, "--append-system-prompt"); args_add(&args, ag->system); }
    if (ag->permission) { args_add(&args, "--permission-mode"); args_add(&args, ag->permission); }
    agent_args_end(ag, &args, prompt->p);

    int status = 0;
    const char *e = spawn_capture(args.v, ag->dir, NULL, 0, &so, &se, &status);
    if (e) { nerr("%s", e); goto done; }

    Value res;
    const char *je;
    json_allow_reserved = true;
    bool decoded = so.len > 0 && json_decode(so.p, so.len, &res, &je);
    json_allow_reserved = false;
    if (!decoded) {
        trim_end(&se);
        trim_end(&so);
        if (status == 127 || status == 126)
            nerr("%.300s — check that Claude Code is installed and that the cmd option is correct", se.len ? se.p : args.v[0]);
        else
            nerr("Claude Code produced unrecognized output (exit code %d): %.300s",
                 status, se.len ? se.p : (so.p ? so.p : ""));
        goto done;
    }
    if (res.t != V_MAP) { nerr("Claude Code's output format is not what was expected"); goto done; }
    tmp_push(res);                              /* 아래에서 객체를 만들 수 있으므로 보호 */

    Value is_err = NIL_V, result = NIL_V, structured;
    map_get_cstr(res.as.m, "is_error", &is_err);
    map_get_cstr(res.as.m, "result", &result);
    if ((is_err.t == V_BOOL && is_err.as.b) || status != 0) {
        nerr("Claude Code error: %.600s",
             result.t == V_STR ? result.as.s->chars : (se.len ? se.p : "unknown error"));
    } else if (text_mode) {
        if (result.t != V_STR) nerr("the answer is empty");
        else { *out = result; ok = true; }
    } else if (!map_get_cstr(res.as.m, "structured_output", &structured) || structured.t != V_MAP) {
        nerr("the agent did not answer in the specified format. Answer received: %.400s",
             result.t == V_STR ? result.as.s->chars : "(none)");
    } else {
        ok = agent_typed(structured, spec, out);
    }
    tmp_pop();

done:
    free(so.p);
    free(se.p);
    free(args.v);
    free(exe_abs);
    return ok;
}

/* 에이전트가 쓴 글에서 JSON 꺼내기: 그대로 읽어 보고, 안 되면 코드 블록 표시나 앞뒤 말을 걷어낸다 */
static bool agent_parse_json(const char *s, int n, Value *out) {
    const char *e;
    bool ok = true;
    json_allow_reserved = true;                 /* 예약어 키는 agent_typed가 알맞은 말로 알려 준다 */
    if (!json_decode(s, n, out, &e)) {
        int a = 0, z = n;
        while (a < z && s[a] != '{' && s[a] != '[') a++;
        while (z > a && s[z - 1] != '}' && s[z - 1] != ']') z--;
        ok = z > a && json_decode(s + a, z - a, out, &e);
    }
    json_allow_reserved = false;
    return ok;
}

/* ----- 그 밖의 CLI (codex, gemini, cli): 표준 출력이 곧 답이다 -----
 * 유형은 프롬프트 끝에 JSON Schema로 적어 알리고, 돌아온 글에서 JSON을 꺼내 읽는다.
 * system 옵션은 따로 넘길 길이 없으므로 프롬프트 앞에 붙인다. */
static bool agent_cli(const Agent *ag, Buf *prompt, Value spec, bool text_mode, const char *schema, Value *out) {
    bool ok = false;
    Buf full = {0}, so = {0}, se = {0};
    Args args = {0};
    char *exe_abs = NULL;

    if (ag->system) { buf_str(&full, ag->system); buf_str(&full, "\n\n"); }
    buf_add(&full, prompt->p, prompt->len);
    if (!text_mode) {
        buf_str(&full, "\n\nAnswer with only a single JSON object that conforms to the JSON Schema below. "
                       "Do not add explanations or code fences.\nJSON Schema: ");
        buf_str(&full, schema);
    }
    agent_args(ag, &args, &exe_abs);
    agent_args_end(ag, &args, full.p);

    int status = 0;
    const char *e = spawn_capture(args.v, ag->dir, NULL, 0, &so, &se, &status);
    if (e) { nerr("%s", e); goto done; }
    trim_end(&se);
    trim_end(&so);
    if (status == 127 || status == 126) {
        nerr("%.300s — check that the program is installed and that the cmd option is correct", se.len ? se.p : args.v[0]);
    } else if (status != 0) {
        nerr("%.100s failed (exit code %d): %.500s", args.v[0], status, se.len ? se.p : (so.p ? so.p : ""));
    } else if (so.len == 0) {
        nerr("the answer is empty%s%.500s", se.len ? ": " : "", se.len ? se.p : "");
    } else if (text_mode) {
        *out = STR_V(str_new(so.p, so.len));
        ok = true;
    } else {
        Value v;
        if (!agent_parse_json(so.p, so.len, &v))
            nerr("the agent did not answer in the specified format (JSON). Answer received: %.400s", so.p);
        else
            ok = agent_typed(v, spec, out);
    }

done:
    free(full.p);
    free(so.p);
    free(se.p);
    free(args.v);
    free(exe_abs);
    return ok;
}

static bool n_agent(int argc, Value *a, Value *out) {
    const Agent *ag = &agents[(int)a[0].as.n];
    Value spec = a[1];
    bool text_mode = spec.t == V_NIL || (spec.t == V_STR && strcmp(spec.as.s->chars, "string") == 0);
    bool ok = false;
    Buf prompt = {0}, schema = {0};

    /* 프롬프트 조각 잇기: 문자열은 그대로, 리스트와 맵은 JSON으로, 나머지는 print처럼 */
    for (int i = 2; i < argc; i++) {
        Value v = a[i];
        if (v.t == V_STR) buf_add(&prompt, v.as.s->chars, v.as.s->len);
        else if (v.t == V_LIST || v.t == V_MAP) {
            const char *e = buf_json(&prompt, v, 0);
            if (e) { nerr("this value cannot be inserted into ${expr} in a prompt: %s", e); goto done; }
        } else buf_value(&prompt, v, false, 0);
    }
    if (prompt.len == 0) { nerr("the prompt is empty"); goto done; }
    if ((int)strlen(prompt.p) != prompt.len) { nerr("a prompt cannot contain a NUL character"); goto done; }

    /* 결과 유형은 {"value": 유형} 객체로 감싼다 (최상위는 객체여야 하므로) */
    if (!text_mode) {
        buf_str(&schema, "{\"type\":\"object\",\"properties\":{\"value\":");
        const char *e = type_schema(&schema, spec, 0);
        if (e) { nerr("%s", e); goto done; }
        buf_str(&schema, "},\"required\":[\"value\"],\"additionalProperties\":false}");
    }

    if (prompt.len > 100000) { nerr("the prompt is too long (up to 100,000 bytes)"); goto done; }
    {                                           /* 로그: 프롬프트는 100자까지만, 넘으면 말줄임표. 줄바꿈은 공백으로 */
        Buf l = {0};
        int chars = 0, i = 0;
        buf_str(&l, ag->name);
        buf_str(&l, ": ");
        while (i < prompt.len && chars < 100) {
            int n = utf8_len((uint8_t)prompt.p[i]);
            if (i + n > prompt.len) n = prompt.len - i;
            if (prompt.p[i] == '\n' || prompt.p[i] == '\r') buf_add(&l, " ", 1);
            else buf_add(&l, prompt.p + i, n);
            i += n;
            chars++;
        }
        if (i < prompt.len) buf_str(&l, "…");
        log_line("ask", l.p, l.len, true);
        free(l.p);
    }
    ok = ag->kind->claude ? agent_claude(ag, &prompt, spec, text_mode, schema.p, out)
                          : agent_cli(ag, &prompt, spec, text_mode, schema.p, out);
    if (ok) {                                   /* 로그: 돌려받은 결과 (오류는 [error]로 남는다) */
        Buf l = {0};
        buf_str(&l, ag->name);
        buf_str(&l, ": ");
        buf_value(&l, *out, false, 0);
        log_line("answer", l.p, l.len, true);
        free(l.p);
    }
done:
    if (!ok) {                                  /* 어느 에이전트에서 난 오류인지 앞에 붙인다 */
        char msg[sizeof nerr_msg];
        snprintf(msg, sizeof msg, "%s", nerr_msg);
        snprintf(nerr_msg, sizeof nerr_msg, "ask(%s): %s", ag->name, msg);
    }
    free(prompt.p);
    free(schema.p);
    return ok;
}

static void define_native(const char *name, NativeFn f) {
    int g = global_slot(name, (int)strlen(name));   /* 배열이 커질 수 있으니 번호부터 받는다 */
    gvals[g] = NATIVE_V(f);
}

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open file: %s\n", path); exit(74); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *buf = xrealloc(NULL, n + 1);
    size_t r = fread(buf, 1, n, f);
    buf[r] = '\0';
    fclose(f);
    return buf;
}

#define MYNA_VERSION "1.0"

int main(int argc, char **argv) {
    bool dump = false, show_version = false;
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0) dump = true;
        else if (strcmp(argv[i], "--version") == 0) show_version = true;
        else if (strcmp(argv[i], "--gc-stress") == 0) gc_stress = true;
        else if (strcmp(argv[i], "--manual-gc") == 0) gc_manual = true;
        else if (strcmp(argv[i], "--log") == 0) {
            if (i + 1 >= argc) { fprintf(stderr, "expected a log file path after --log\n"); return 64; }
            log_path = argv[++i];
        }
        else {                                      /* 스크립트 이름 뒤는 모두 스크립트의 인자: args() */
            path = argv[i];
            script_argc = argc - i - 1;
            script_argv = argv + i + 1;
            break;
        }
    }
    if (show_version) { printf("Myna " MYNA_VERSION "\n"); return 0; }
    if (!path) { fprintf(stderr, "usage: myna [--version] [-d] [--gc-stress] [--manual-gc] [--log logfile] file.myn [args...]\n"); return 64; }
    log_script = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    if (!log_path) {                                /* 기본 로그 파일: 스크립트 이름의 .myn을 .log로 */
        size_t n = strlen(path);
        if (n > 4 && strcmp(path + n - 4, ".myn") == 0) n -= 4;
        log_path = malloc(n + 5);
        if (!log_path) return 70;
        memcpy(log_path, path, n);
        strcpy(log_path + n, ".log");
    }

    static const struct { const char *name; NativeFn fn; } natives[] = {
        {"clock", n_clock}, {"sqrt", n_sqrt}, {"floor", n_floor}, {"len", n_len},
        
        {"type", n_type},
        {"split", n_split}, {"input", n_input}, {"args", n_args}, {"log", n_log}, {"sleep", n_sleep},
        {"to_json", n_to_json}, {"from_json", n_from_json}, {"gc", n_gc},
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
