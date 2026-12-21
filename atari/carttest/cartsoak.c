/* Long cartridge read test for TheHulk, for faults too rare for CARTTEST.
 *
 * Reads the GEMDRIVE image on the cartridge ($FA0000, only reads, never written) for some
 * minutes and compares it with a copy in RAM. Four ways: long reads, word reads, long reads
 * that alternate with reads of ROM3, and running a routine of GEMDRIVE from the cartridge
 * with the instruction cache off, so that every instruction is fetched over the bus.
 * Any key stops the test. The results go to the screen and, every minute, to CARTSOAK.TXT.
 */
#include <osbind.h>

#define ROM4        ((const unsigned long *)0xFA0000L)
#define READ_BUFFER ((const unsigned long *)0xFB0108L)
#define IMAGE_LONGS 2560L           // 10 KB
#define MINUTES     15
#define TICKS       200L
#define SLICE       (10 * TICKS)    // per way of reading, before a look at the keyboard
#define WAYS        4
#define MAX_SHOWN   12              // per way of reading
#define HZ200       (*(volatile unsigned long *)0x4BAL)
#define REPORT_FILE "N:\\FALCON\\CARTSOAK.TXT"

static const char *const way_name[WAYS] = { "long reads     ", "word reads     ", "ROM4 and ROM3  ", "code from ROM4 " };

static unsigned long rom[IMAGE_LONGS], buf[IMAGE_LONGS];    // what the cartridge must give
static unsigned long passes[WAYS], errors[WAYS];
static unsigned char dst[1040];
static struct { unsigned long addr, want, got, again; int way; } shown[WAYS * MAX_SHOWN];
static int n_shown, way_shown[WAYS];
static const void *copy_code;       // _fread_copy_code in gemdrive.s, on the cartridge
static short report = -1;

static void out(const char *s)
{
    long n = 0;
    while (s[n])
        n++;
    (void)Cconws(s);
    if (report >= 0)
        Fwrite(report, n, s);
}

static void out_dec(unsigned long v)
{
    char b[12];
    int i = 11;
    b[i] = 0;
    do {
        b[--i] = '0' + v % 10;
        v /= 10;
    } while (v);
    out(b + i);
}

static void out_hex(unsigned long v)
{
    char b[9];
    b[8] = 0;
    for (int i = 7; i >= 0; i--, v >>= 4)
        b[i] = "0123456789ABCDEF"[v & 15];
    out(b);
}

static void note(int way, unsigned long addr, unsigned long want, unsigned long got, unsigned long again)
{
    errors[way]++;
    if (way_shown[way] == MAX_SHOWN)
        return;
    way_shown[way]++;
    shown[n_shown].way = way;
    shown[n_shown].addr = addr;
    shown[n_shown].want = want;
    shown[n_shown].got = got;
    shown[n_shown].again = again;
    n_shown++;
}

// The value two of three reads agree on
static unsigned long sure(const volatile unsigned long *p)
{
    unsigned long a = *p, b = *p, c = *p;
    return (a & b) | (a & c) | (b & c);
}

static void take_reference(void)    // after every GEMDOS call: it can change the buffer
{
    for (long i = 0; i < IMAGE_LONGS; i++)
        buf[i] = sure(READ_BUFFER + i);
}

/* The loops stop at the first difference: *got is then what was read. They return the number
 * of units left, 0 when all was right. */
static long cmp_long(const unsigned long *src, const unsigned long *ref, long n, unsigned long *got)
{
    unsigned long v;
    __asm__ volatile ("1: move.l (%0)+,%3\n cmp.l (%1)+,%3\n bne.s 2f\n subq.l #1,%2\n bne.s 1b\n2:"
                      : "+a" (src), "+a" (ref), "+d" (n), "=&d" (v) : : "memory", "cc");
    *got = v;
    return n;
}

static long cmp_word(const unsigned long *src, const unsigned long *ref, long n, unsigned long *got)
{
    unsigned long v = 0;
    __asm__ volatile ("1: move.w (%0)+,%3\n cmp.w (%1)+,%3\n bne.s 2f\n subq.l #1,%2\n bne.s 1b\n2:"
                      : "+a" (src), "+a" (ref), "+d" (n), "+d" (v) : : "memory", "cc");
    *got = v & 0xFFFF;
    return n;
}

static void pass_long(void)
{
    long i = 0;
    while (i < IMAGE_LONGS) {
        unsigned long got;
        long left = cmp_long(ROM4 + i, rom + i, IMAGE_LONGS - i, &got);
        if (!left)
            break;
        i = IMAGE_LONGS - left;
        note(0, (unsigned long)(ROM4 + i), rom[i], got, *(const volatile unsigned long *)(ROM4 + i));
        i++;
    }
}

static void pass_word(void)
{
    const unsigned short *src = (const unsigned short *)ROM4, *ref = (const unsigned short *)rom;
    long i = 0, n = IMAGE_LONGS * 2;
    while (i < n) {
        unsigned long got;
        long left = cmp_word((const unsigned long *)(src + i), (const unsigned long *)(ref + i), n - i, &got);
        if (!left)
            break;
        i = n - left;
        note(1, (unsigned long)(src + i), ref[i], got, *(const volatile unsigned short *)(src + i));
        i++;
    }
}

static void pass_mixed(void)
{
    const volatile unsigned long *a = ROM4, *b = READ_BUFFER;
    for (long i = 0; i < IMAGE_LONGS; i++) {
        unsigned long x = a[i], y = b[i];
        if (x != rom[i])
            note(2, (unsigned long)(a + i), rom[i], x, a[i]);
        if (y != buf[i])
            note(2, (unsigned long)(b + i), buf[i], y, b[i]);
    }
}

static unsigned long set_cacr(unsigned long v)      // returns the old value; 68030 only
{
    register unsigned long d0 __asm__("d0") = v;
    register unsigned long d1 __asm__("d1");
    __asm__ volatile (".word 0x4E7A,0x1002\n .word 0x4E7B,0x0002" : "=r" (d1) : "r" (d0) : "memory");
    return d1;
}

static void run_code(long n)
{
    register long d0 __asm__("d0") = n;
    register unsigned char *a4 __asm__("a4") = dst;
    register const void *a0 __asm__("a0") = copy_code;
    __asm__ volatile ("jsr (%2)" : "+d" (d0), "+a" (a4), "+a" (a0) : : "d1", "d7", "a5", "memory", "cc");
    long d0_after = d0;
    unsigned char *a4_after = a4;
    if (d0_after != n)
        note(3, (unsigned long)copy_code, n, d0_after, 0);
    if (a4_after != dst + n)
        note(3, (unsigned long)copy_code, (unsigned long)(dst + n), (unsigned long)a4_after, 1);
    const unsigned char *ref = (const unsigned char *)buf;
    long bad = 0, first = 0;            // one line per call: the first wrong byte, and how many
    for (long i = 0; i < n; i++)
        if (dst[i] != ref[i] && !bad++)
            first = i;
    if (bad)
        note(3, (unsigned long)READ_BUFFER + first, ref[first], dst[first], bad);
}

static void pass_code(int is030)
{
    unsigned long old = 0;
    if (is030)
        old = set_cacr(0x0808);     // both caches off and empty: every instruction from the bus
    for (int i = 0; i < 100; i++)
        run_code(15);
    run_code(1023);
    if (is030)
        set_cacr(old | 0x0808);
}

static void find_code(void)
{
    static const unsigned short sig[] = { 0x4BF9, 0x00FB, 0x0108, 0x2E0C, 0x0807, 0x0000 };
    const unsigned short *w = (const unsigned short *)rom;
    for (long i = 0; i < IMAGE_LONGS * 2 - 6; i++) {
        int k = 0;
        while (k < 6 && w[i + k] == sig[k])
            k++;
        if (k == 6) {
            copy_code = (const unsigned short *)ROM4 + i;
            return;
        }
    }
}

static void write_report(unsigned long seconds, const char *state)
{
    long h = Fcreate(REPORT_FILE, 0);
    report = h >= 0 ? h : -1;
    out("\r\nTheHulk long cartridge test: ");
    out(state);
    out(", ");
    out_dec(seconds);
    out(" s\r\n");
    for (int w = 0; w < WAYS; w++) {
        out(way_name[w]);
        out(" ");
        out_dec(w == 3 ? passes[w] * 101 : passes[w] * (IMAGE_LONGS * 2 / 1024) * (w == 2 ? 2 : 1));
        out(w == 3 ? " calls, wrong " : " K words, wrong ");
        out_dec(errors[w]);
        out("\r\n");
    }
    for (int i = 0; i < n_shown; i++) {
        out(way_name[shown[i].way]);
        out(" ");
        out_hex(shown[i].addr);
        out(" want ");
        out_hex(shown[i].want);
        out(" got ");
        out_hex(shown[i].got);
        out(" again ");
        out_hex(shown[i].again);
        out("\r\n");
    }
    if (report >= 0)
        Fclose(report);
    report = -1;
}

int main(void)
{
    long stack = Super(0L);
    int is030 = *(volatile unsigned short *)0x59EL != 0;    // _longframe: not a 68000
    unsigned long cacr = 0;
    if (is030) {                    // data cache off, or a second read may not reach the bus
        cacr = set_cacr(0x0808);
        set_cacr((cacr & ~0x0100UL) | 0x0808);
    }
    for (long i = 0; i < IMAGE_LONGS; i++)
        rom[i] = sure(ROM4 + i);
    unsigned long start = HZ200;
    Super(stack);

    find_code();
    out("TheHulk long cartridge test, ");
    out_dec(MINUTES);
    out(" minutes. A key stops it.\r\n");
    if (!copy_code)
        out("GEMDRIVE routine not found: no code test\r\n");
    write_report(0, "started");

    unsigned long seconds = 0, next = 60;
    int stop = 0;
    while (!stop && seconds < MINUTES * 60L) {
        stack = Super(0L);
        take_reference();
        for (int w = 0; w < WAYS && !stop; w++) {
            if (w == 3 && !copy_code)
                break;
            unsigned long t = HZ200;
            while (HZ200 - t < SLICE) {
                switch (w) {
                case 0: pass_long(); break;
                case 1: pass_word(); break;
                case 2: pass_mixed(); break;
                default: pass_code(is030); break;
                }
                passes[w]++;
            }
            stop = Bconstat(2) != 0;
        }
        seconds = (HZ200 - start) / TICKS;
        Super(stack);
        if (seconds >= next && !stop) {
            write_report(seconds, "busy");
            next = seconds + 60;
        }
    }
    if (stop)
        Crawcin();
    if (is030) {
        stack = Super(0L);
        set_cacr(cacr | 0x0808);
        Super(stack);
    }
    write_report(seconds, stop ? "stopped" : "done");
    out("See N:\\FALCON\\CARTSOAK.TXT. Press a key.\r\n");
    Crawcin();
    return 0;
}
