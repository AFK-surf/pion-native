/* What the machine code of the program says of a return address: which call stands in front of it, and how much the function around it has
 * on its stack there. A part of `pion_aio_tasks.h`, behind `pion_aio_symbols.h`.
 *
 * The second is asked on x86-64 only, on Linux and Windows. C keeps no chain of frames there, and what a compiler writes down about
 * them for debuggers `pionc` leaves out of a program. But the code says it too, since each instruction that moves the stack pointer
 * says by how much. So the code is gone through from where the function begins, wherever it leads, until it comes to that place. What
 * was put on the stack by then, and not taken off again, is what lies there, and right above it is the address to which the function
 * returns. Where a jump goes that reads its target from a table nobody can see that way. Such a place is reached from the other side:
 * on from there, until the function returns with nothing left on its stack, or until something comes that the way from the beginning
 * has been to.
 *
 * That is exact, but for two things. Whoever is called is taken for one that comes back: what lies behind a call of `abort` is another
 * piece of the function, or the next one, and may have another stack. So of two ways the one with fewer calls counts. And a function
 * that wants its stack to begin at a multiple of 16 bytes, as many do that MinGW's GCC compiles, may put 8 bytes there or none
 * (OR_8_MORE). Where that is not enough `spot_walk` asks for a proof (`back.sure`). */
#if defined(__x86_64__) && !defined(__APPLE__)
#define READS_CODE 1
#else
#define READS_CODE 0 /* there a register leads from each frame to the next, through those of C too */
#endif
static int32_t int_at(const uint8_t *p) {
  int32_t v;
  memcpy(&v, p, sizeof v);
  return v;
}
static uint32_t code_at(const program *g, uintptr_t v) { return v > g->text && v < g->end ? (uint32_t)(v - g->text) : 0; }

#ifdef __x86_64__
/* ---- Instructions ---- */
typedef struct {
  uint32_t size;   /* 0: not known */
  uint32_t op;     /* its first byte; behind 0x0f 0x100 and the next one; 0x200 for all that take more */
  uint8_t rex, rm; /* the bytes of that name. 0: it has none */
  uint8_t at_rsp;  /* it is about the memory at %rsp and `off` */
  int32_t off, by; /* what it adds to an address; the number at its end */
} insn;
/* What follows such a byte. `m`: ModRM, that is registers and memory. `b`, `w`, `d`, `q`: a number of 1, 2, 4 or 8 bytes. `B`, `D`: both;
 * `F`: both, if ModRM says so. `.`: nothing. `x`: not known, or it is no instruction in this mode. */
static const char g_ops[] =
    "mmmmbdxxmmmmbdxx" "mmmmbdxxmmmmbdxx" "mmmmbdxxmmmmbdxx" "mmmmbdxxmmmmbdxx" "xxxxxxxxxxxxxxxx" "................"
    "xxxmxxxxdDbB...." "bbbbbbbbbbbbbbbb" "BDxBmmmmmmmmmmmm" "..........x....." "qqqq....bd......" "bbbbbbbbdddddddd"
    "BBw.xxBDx.w..bx." "mmmmxxx.mmmmmmmm" "bbbbbbbbddxb...." "x.xx..FF......mm";
static const char g_ops_0f[] =
    "mmmmx.....x.xm.x" "mmmmmmmmmmmmmmmm" "mmmmxxxxmmmmmmmm" "........mxBxxxxx" "mmmmmmmmmmmmmmmm" "mmmmmmmmmmmmmmmm"
    "mmmmmmmmmmmmmmmm" "BBBBmmm.mmmmmmmm" "dddddddddddddddd" "mmmmmmmmmmmmmmmm" "...mBmxx...mBmmm" "mmmmmmmmmmBmmmmm"
    "mmBmBBBm........" "mmmmmmmmmmmmmmmm" "mmmmmmmmmmmmmmmm" "mmmmmmmmmmmmmmmm";
/* A real instruction has at most 15 bytes. While looking for one we may also see a prefix, a register and
 * a displacement that cannot occur together. Leave room for all of them before rejecting it. */
#define INSN_MOST 24
static insn insn_at(const uint8_t *p) {
  insn i = {0};
  const uint8_t *q = p;
  int half = 0;
  for (; memchr("\x66\xf0\xf2\xf3\x2e\x36\x3e\x26\x64\x65\x67", *q, 11); q++) {
    half |= *q == 0x66;
    if (q - p == 4) return i;
  }
  if ((*q & 0xf0) == 0x40) i.rex = *q++;
  i.op = *q++;
  char is = g_ops[i.op];
  if (i.op == 0x0f) {
    i.op = 0x100 | *q++;
    is = g_ops_0f[i.op & 255];
    if (i.op == 0x138 || i.op == 0x13a) { i.op = 0x200; q++; }
  } else if (i.op == 0xc5 || i.op == 0xc4 || i.op == 0x62) { /* AVX */
    int map = i.op == 0xc5 ? 1 : *q & 7;
    q += i.op == 0xc5 ? 1 : i.op == 0xc4 ? 2 : 3;
    is = map == 1 ? g_ops_0f[*q] : map == 3 ? 'B' : 'm';
    i.op = 0x200;
    q++;
  }
  if (is == 'x') return i;
  if (is == 'm' || (is >= 'A' && is <= 'Z')) {
    i.rm = *q++;
    int mod = i.rm >> 6, low = i.rm & 7;
    if (mod != 3 && low == 4) { /* SIB */
      i.at_rsp = *q == 0x24 && !(i.rex & 3);
      if ((*q++ & 7) == 5 && !mod) low = 5;
    }
    if (mod == 1) i.off = (int8_t)*q++;
    else if (mod == 2 || (!mod && low == 5)) { i.off = int_at(q); q += 4; }
    is = is == 'B' ? 'b' : is == 'D' ? 'd' : is == 'F' && !(i.rm >> 4 & 3) ? (i.op & 1 ? 'd' : 'b') : '.';
  }
  int branch = i.op == 0xe8 || i.op == 0xe9 || i.op >> 4 == 0x18;
  if (is == 'd' && i.rex & 8 && i.op >> 3 == 0xb8 >> 3) is = 'q';
  else if (is == 'd' && half && !branch) is = 'w';
  if (is == 'b') i.by = (int8_t)*q;
  else if (is == 'd') i.by = int_at(q);
  i.size = (uint32_t)(q - p) + (is == 'b' ? 1 : is == 'w' ? 2 : is == 'd' ? 4 : is == 'q' ? 8 : 0);
  if (i.size > 15) i.size = 0;
  return i;
}
#if READS_CODE
/* What it does. GOES_ON: it puts `more` on the stack, or takes that off it if it is less than 0. SETS_BP: it has %rbp point there, or
 * `more` below. GOES_BACK: it has the stack end where %rbp points to, or `more` below. ALIGNS: the stack ends at a multiple of 16 then.
 * PUTS_RAX: it puts as much there as %rax says. JUMPS_BY: it goes on where a table or a pointer says. ENDS: nothing comes behind it, or
 * nobody knows how much is on the stack then. */
enum { GOES_ON, SETS_BP, GOES_BACK, ALIGNS, PUTS_RAX, JUMPS, MAY_JUMP, CALLS, JUMPS_BY, RETURNS, ENDS };
static int insn_does(const insn *i, int32_t *more) {
  uint32_t mod = i->rm >> 6, reg = i->rm >> 3 & 7, low = i->rm & 7;
  int from = i->rm && reg == 4 && !(i->rex & 4), at = mod == 3 && low == 4 && !(i->rex & 1); /* %rsp is one of the two, */
  int with = reg == 5 && !(i->rex & 4) && i->rex & 8, by = low == 5 && !(i->rex & 1) && i->rex & 8; /* and all of %rbp is */
  *more = 0;
  if (!i->size || i->by == INT32_MIN || i->off == INT32_MIN) return ENDS;
  if (i->op >> 4 == 7 || i->op >> 4 == 0x18) return MAY_JUMP;
  switch (i->op) {
    case 0x5c: if (!(i->rex & 1)) return ENDS; /* pop %rsp */
      /* fall through */
    case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5d: case 0x5e: case 0x5f: case 0x8f: case 0x9d: *more = -8; return GOES_ON;
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: case 0x68: case 0x6a: case 0x9c: *more = 8; return GOES_ON;
    case 0xe8: return CALLS;
    case 0xe9: case 0xeb: return JUMPS;
    case 0xe0: case 0xe1: case 0xe2: case 0xe3: return MAY_JUMP;
    case 0xc2: case 0xc3: return RETURNS;
    case 0xc9: *more = -8; return GOES_BACK; /* leave */
    case 0xcc: case 0xf4: case 0x10b: return ENDS; /* int3, hlt, ud2 */
    case 0xff:
      *more = reg == 6 ? 8 : 0;
      return reg == 2 ? CALLS : reg == 4 ? (i->rm == 0x25 ? RETURNS : JUMPS_BY) : GOES_ON; /* jmp *..(%rip) leads to a library */
    case 0x81: case 0x83:
      if (!at) return GOES_ON;
      if (!(i->rex & 8)) return ENDS;
      if (reg == 4) return i->by == -16 ? ALIGNS : ENDS;
      *more = reg == 5 ? i->by : -i->by;
      return reg == 5 || reg == 0 ? GOES_ON : ENDS;
    case 0x89: /* mov */
      if (at) return with ? GOES_BACK : ENDS;
      return from && mod == 3 && by ? SETS_BP : GOES_ON;
    case 0x8d: /* lea */
      if (!from && !(with && i->at_rsp)) return GOES_ON;
      *more = -i->off;
      if (!from) return SETS_BP;
      return i->at_rsp && i->rex & 8 ? GOES_ON : by && mod ? GOES_BACK : ENDS;
    case 0x29: return !at ? GOES_ON : i->rex == 0x48 && reg == 0 ? PUTS_RAX : ENDS;
    case 0x01: case 0x09: case 0x21: case 0x31: case 0x87: case 0xc7: return at ? ENDS : GOES_ON;
    case 0x03: case 0x0b: case 0x23: case 0x2b: case 0x33: case 0x8b: return from ? ENDS : GOES_ON;
    case 0x39: case 0x3b: return from || at ? ENDS : GOES_ON; /* that ends the loop which touches each page of a big frame */
    default: return GOES_ON;
  }
}
#endif
/* The size of the call through a pointer that is there. 0: there is none. */
static uint32_t calls_pointer(const uint8_t *p) {
  insn i = insn_at(p);
  return i.op == 0xff && (i.rm >> 3 & 7) == 2 ? i.size : 0;
}
#endif

/* ---- Calls ---- */
#define NO_CALL UINT32_MAX
#define BY_POINTER (UINT32_MAX - 1)
/* The call that ends in front of `at`: where it goes to. */
static uint32_t call_before(const program *g, uint32_t at) {
  const uint8_t *p = (const uint8_t *)g->text + at;
#ifdef __aarch64__
  if (at < 4 || at % 4) return NO_CALL;
  uint32_t w = (uint32_t)int_at(p - 4);
  if ((w & 0xfffffc1f) == 0xd63f0000) return BY_POINTER;
  if ((w & 0xfc000000) != 0x94000000) return NO_CALL;
  int64_t to = (int64_t)at - 4 + ((int32_t)(w << 6) >> 4);
#else
  uintptr_t start;
  int64_t to = at >= 5 && p[-5] == 0xe8 ? (int64_t)at + int_at(p - 4) : -1;
  int known = to > 0 && code_at(g, g->text + (uintptr_t)to);
  if (!known || (g->names && (!function_at(g, g->text + (uintptr_t)to, &start) || start != g->text + (uintptr_t)to)))
    for (uint32_t n = 2; n <= 8 && n <= at; n++) {
      const uint8_t *q = p - n;
      uint8_t last[INSN_MOST] = {0};
      if (g->end - (uintptr_t)q < INSN_MOST) {
        memcpy(last, q, n);
        q = last;
      }
      if (calls_pointer(q) == n) return BY_POINTER;
    }
  if (!known) return NO_CALL;
#endif
  return to > 0 && code_at(g, g->text + (uintptr_t)to) ? (uint32_t)to : BY_POINTER;
}
/* On macOS a call from one file to another goes by a piece of code that jumps to where a place of its own says. That may lie outside of
 * this program: NOWHERE. */
static uint32_t goes_to(const program *g, const tube *t, uint32_t at) {
#ifdef __APPLE__
  if (g->stubs && g->text + at >= g->stubs) {
    const uint8_t *p = (const uint8_t *)g->text + at;
    if (g->end - (uintptr_t)p < 8) return NOWHERE;
    uintptr_t from = 0, v;
#ifdef __aarch64__ /* adrp x16, ..; ldr x16, [x16, ..]; br x16 */
    uint32_t a = (uint32_t)int_at(p), b = (uint32_t)int_at(p + 4);
    if ((a & 0x9f000000) == 0x90000000 && (b & 0xffc00000) == 0xf9400000)
      from = ((uintptr_t)p & ~(uintptr_t)0xfff) + (uintptr_t)((int64_t)((uint64_t)((a >> 5 & 0x7ffff) << 2 | (a >> 29 & 3)) << 43) >> 31) + (b >> 10 & 0xfff) * 8;
#else /* jmp *..(%rip) */
    if (p[0] == 0xff && p[1] == 0x25) from = (uintptr_t)p + 6 + (uintptr_t)(intptr_t)int_at(p + 2);
#endif
    if (!from || !peek_one(t, (const void *)from, sizeof v, &v)) return NOWHERE;
    at = code_at(g, v);
    return at && v < g->stubs ? at : NOWHERE;
  }
#endif
  (void)g, (void)t;
  return at;
}
#if defined(__aarch64__) || defined(PION_AIO_TESTING)
/* On arm64, getting t_sched can itself take a call through a pointer (a TLS descriptor), or the linker can
 * do away with that call. Take the last BLR before fiber_once returns or jumps to fiber_done. */
static uint32_t last_blr(const program *g, uint32_t at, uint32_t end) {
  int32_t next = keys_find(g->starts, g->n, at) + 1;
  if (next < g->n && g->starts[next] >> 32 < end) end = (uint32_t)(g->starts[next] >> 32);
  uint32_t behind = 0;
  for (; at < end && end - at >= 4; at += 4) {
    uint32_t i = (uint32_t)int_at((const uint8_t *)g->text + at);
    if ((i & 0xfffffc1f) == 0xd63f0000) behind = at + 4;
    if ((i & 0xfc000000) == 0x14000000 || (i & 0xfffffc1f) == 0xd65f0000 || (i & 0xfffffc1f) == 0xd61f0000) break; /* b, ret, br */
  }
  return behind;
}
#endif
/* Where the call of the task itself in fiber_once returns to. */
static uint32_t behind_pointer(const program *g, uintptr_t f) {
  uint32_t at = code_at(g, f);
  if (!at) return 0;
  uint32_t size = (uint32_t)(g->end - g->text);
  uint32_t end = size - at < 4096 ? size : at + 4096;
#ifdef __aarch64__
  return last_blr(g, at, end);
#else
#ifdef __APPLE__
  int skip = 1; /* t_sched */
#else
  int skip = 0;
#endif
  for (uint32_t n; at < end && end - at >= INSN_MOST && (n = insn_at((const uint8_t *)g->text + at).size); at += n) {
    if (calls_pointer((const uint8_t *)g->text + at) && !skip--) return at + n;
  }
  return 0;
#endif
}

#if READS_CODE
/* ---- Ways through the code ---- */
#define NOT_KNOWN INT32_MIN
#define OR_8_MORE 1 /* in how much is on the stack, which is a multiple of 8: or that and 8 more */
#define BLOCKS 1024
#define ON_FROM 1 /* its beginning */
#define ON_TO 2   /* its end */
typedef struct {
  uint32_t at;
  int32_t has; /* so much more is on the stack than where the way began */
  int32_t bp;  /* and so much more was there where %rbp points to. NOT_KNOWN: that was not set on this way */
} step;
typedef struct {
  const uint8_t *code;
  uint32_t size;
  int32_t by_table; /* what is on the stack where the function jumps to where a table says, if there are several `wants` before all others */
  int32_t wants;
  int by_pointer;   /* it may end in another one, whichever a pointer says */
  uint32_t nseen, round;
  struct { step is; uint32_t when; } seen[4 * BLOCKS]; /* where something can be jumped to. `when`: `round` and how it was come to, ON_FROM or
                                                        * ON_TO. No more than `round`: nothing is here */
  step now[BLOCKS], later[BLOCKS];
} ways;
static void ways_new(ways *w) {
  if (w->round > UINT32_MAX - 4) {
    memset(w->seen, 0, sizeof w->seen); /* that takes longer than most ways, so it is not done for each */
    w->round = 0;
  }
  w->round += 2;
  w->nseen = 0;
  w->by_table = w->wants = NOT_KNOWN;
  w->by_pointer = 0;
}
/* What a function calls that is about to put more than a page on its stack, where MinGW's compilers are at work: it touches every page of
 * as much as %rax says, and changes nothing. push %rcx; push %rax; cmp $4096, %rax. */
static int is_probe(const ways *w, uint32_t at) { return at < w->size && w->size - at > 8 && !memcmp(w->code + at, "\x51\x50\x48\x3d\x00\x10\x00\x00", 8); }
/* Goes on from `at`, wherever the code leads, but at no jump out of `from` to `end` that a function may leave by. What is on the stack
 * once it comes to `to`. ON_TO: how much is taken off it before it returns, or comes to where ON_FROM has been. */
static int32_t way_go(ways *w, int way, uint32_t at, uint32_t to, uint32_t from, uint32_t end) {
  uint32_t nnow = 1, nlater = 0, left = 256 * BLOCKS;
  int32_t found = NOT_KNOWN;
  w->now[0] = (step){at, 0, NOT_KNOWN};
  for (;;) {
    if (!nnow) { /* one call more */
      if (found != NOT_KNOWN || !nlater) return found;
      memcpy(w->now, w->later, nlater * sizeof w->now[0]);
      nnow = nlater;
      nlater = 0;
    }
    step s = w->now[--nnow];
    int32_t rax = 0, probed = 0; /* the number that was put there last, and the one that was there at a probe */
    for (int new = 1;;) {
      if (new) {
        uint32_t i = s.at * 2654435769u >> 8;
        while (w->seen[i % (4 * BLOCKS)].when > w->round && w->seen[i % (4 * BLOCKS)].is.at != s.at) i++;
        i %= 4 * BLOCKS;
        if (w->seen[i].when > w->round) {
          if (w->seen[i].when != w->round + (uint32_t)way) found = w->seen[i].is.has - s.has;
          break;
        }
        if (w->nseen++ == 2 * BLOCKS) return NOT_KNOWN;
        w->seen[i].is = s;
        w->seen[i].when = w->round + (uint32_t)way;
      }
      if (s.at == to) { found = s.has; break; }
      if (s.at >= w->size || w->size - s.at < INSN_MOST || !left) break;
      left--;
      int32_t more;
      insn i = insn_at(w->code + s.at);
      int does = insn_does(&i, &more);
      if (i.op == 0xb8 && !(i.rex & 9)) rax = i.by; /* mov $.., %eax */
      if (i.op == 0xe8 && is_probe(w, s.at + i.size + (uint32_t)i.by)) { does = GOES_ON; probed = rax; }
      if (does == RETURNS && way == ON_TO && !(s.has & OR_8_MORE)) found = -s.has;
      if (does == JUMPS_BY && way == ON_FROM) {
        if (!s.has) w->by_pointer = 1;
        else if (w->by_table == NOT_KNOWN || s.has == w->wants) w->by_table = s.has;
      }
      if (does >= JUMPS_BY || (does == GOES_BACK && s.bp == NOT_KNOWN) || (does == ALIGNS && s.has & OR_8_MORE) || (does == PUTS_RAX && !probed)) break;
      /* A way through data or padding can give impossible sizes. Stop before their sum can overflow. */
      if (more > (1 << 28) || more < -(1 << 28) || (does == PUTS_RAX && (probed < 0 || probed > (1 << 28)))) break;
      s.at += i.size;
      if (does == SETS_BP) s.bp = s.has + more;
      else if (does == GOES_BACK) s.has = s.bp + more;
      else if (does == ALIGNS) s.has |= OR_8_MORE;
      else if (does == PUTS_RAX) s.has = (s.has + probed) | OR_8_MORE; /* nobody looked whether %rax was changed in between: that has to be shown, too */
      else s.has += more;
      if (s.has < -(1 << 28) || s.has > (1 << 28)) break;
      new = does == MAY_JUMP;
      if (does == CALLS) {
        if (nlater == BLOCKS) return NOT_KNOWN;
        w->later[nlater++] = s;
        break;
      }
      if (does < JUMPS) continue;
      uint32_t there = s.at + (uint32_t)i.by;
      if (there < w->size && (way == ON_TO || s.has || (there >= from && there < end))) {
        if (nnow == BLOCKS) return NOT_KNOWN;
        w->now[nnow++] = (step){there, s.has, s.bp};
      }
      if (does == JUMPS) break;
    }
  }
}
#endif
