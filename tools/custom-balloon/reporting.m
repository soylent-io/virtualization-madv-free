// Free page reporting with a custom virtio balloon in the host app and an unpatched guest kernel
// (private _VZCustomVirtioDevice API, macOS 26). No balloon target: the guest reports free
// memory by itself, and libvzunmap.dylib in the VM service frees it (interpose/vzunmap_mailbox.h).
//   lib      send reported pages to the library
//   control  only locate them
// VZ gives no addresses for the device-writable buffers Linux reports, so the app writes a marker
// through the API, finds the (packed) virtqueue in guest RAM by it, and reads the addresses there.
// Needs com.apple.private.virtualization, so AMFI must be off. Run it with run-reporting.sh.
// PRESSURE_MIB "frag" instead tests fragmented free memory: 500 MiB free in 64 KiB holes.
// ORDER sets page_reporting.page_reporting_order (default 9: 2 MiB blocks; 0: single pages).
// usage: reporting KERNEL INITRD lib|control PRESSURE_MIB|frag [ORDER [GUEST_MIB]]
#import <Virtualization/Virtualization.h>
#import <objc/message.h>
#include <notify.h>
#include <sys/mman.h>
#include "../../interpose/vzunmap_mailbox.h"
#define MSG(R, ...) ((R(*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define S(x) NSSelectorFromString(@x)
#define F_REPORTING 5

typedef struct { uint64_t addr; uint32_t len; uint16_t id, flags; } desc_t; // packed ring; flags: NEXT 1, WRITE 2

// Guest RAM on Intel: up to 3 GiB from 0, the rest from 4 GiB. A mapping can't cross the gap.
static struct { uint64_t gpa, len; } part[2];
static int parts;
static uint64_t highBytes; // reported memory at or above 4 GiB

static id dev, ringMem;
static desc_t *ring;
static uint32_t pos, qsize; // next descriptor; ring size, 0 until the first wrap shows it
static BOOL useLib;
static int token;
static pid_t vmpid;
static uint64_t reports, unlocated, located, freed, failed, timeouts, waitNs;

static id guestMem(uint64_t gpa, uint64_t len) {
    return MSG(id, uint64_t, uint64_t)(dev, S("guestMemoryAtPhysicalAddress:length:"), gpa, len);
}
static char *bytes(id m) { return (char *)MSG(void *)(m, S("mutableBytes")); }

static NSString *sh(NSString *c) {
    FILE *f = popen(c.UTF8String, "r");
    char b[512];
    NSMutableString *o = [NSMutableString new];
    while (fgets(b, 512, f)) [o appendString:@(b)];
    pclose(f);
    return [o stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
}

static void snap(const char *what) {
    NSString *fp = sh([NSString stringWithFormat:@"footprint %d 2>/dev/null | grep -o 'Footprint: [0-9.]* [KMG]B' | head -1 | cut -d' ' -f2-", vmpid]);
    printf("%-28s VM footprint %s | reports %llu, located %llu MiB, freed %llu MiB\n", what, fp.UTF8String,
           reports, located >> 20, freed >> 20);
}

static BOOL inRam(uint64_t gpa, uint64_t len) {
    for (int i = 0; i < parts; i++)
        if (gpa >= part[i].gpa && len <= part[i].len && gpa - part[i].gpa <= part[i].len - len) return YES;
    return NO;
}

// Descriptors of the element at ring index h if they add up to `total` bytes, else 0.
static int chain(desc_t *d, uint32_t h, uint32_t n, uint64_t total) {
    uint64_t sum = 0;
    for (int k = 0; k < VZUNMAP_MAXN; k++) {
        desc_t *x = &d[(h + k) % n];
        if (!x->len || ((x->addr | x->len) & 4095) || !inRam(x->addr, x->len) || !(x->flags & 2)) return 0;
        sum += x->len;
        if (!(x->flags & 1)) return sum == total ? k + 1 : 0;
    }
    return 0;
}
static BOOL marked(uint64_t gpa, uint64_t mark) { return *(uint64_t *)bytes(guestMem(gpa, 4096)) == mark; }

static void findRing(uint64_t total, uint64_t mark) {
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), at = 0;
    int hits = 0;
    for (int i = 0; i < parts; i++) @autoreleasepool {
        id mem = guestMem(part[i].gpa, part[i].len);
        if (!mem) { printf("no mapping for guest RAM at 0x%llx\n", part[i].gpa); continue; }
        char *ram = bytes(mem), *v = malloc(part[i].len >> 12);
        mincore(ram, part[i].len, v);
        for (uint64_t p = 0; p < part[i].len >> 12; p++) {
            desc_t *d = (desc_t *)(ram + (p << 12));
            if ((v[p] & 1) && chain(d, 0, 256, total) && marked(d->addr, mark)) { hits++; at = part[i].gpa + (p << 12); }
        }
        free(v);
    }
    printf("queue search: %d match(es), ring at 0x%llx, %llu ms\n", hits, at, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000);
    if (hits != 1) return;
    // The ring size isn't known yet: map up to 1024 descriptors, less at the end of a part.
    uint64_t len = 16384;
    while (len > 4096 && !inRam(at, len)) len /= 2;
    ringMem = guestMem(at, len); ring = (desc_t *)bytes(ringMem); pos = 0;
}

static int locate(uint64_t total, uint64_t mark) {
    if (!ring) findRing(total, mark);
    if (!ring) return 0;
    if (qsize) { int k = chain(ring, pos, qsize, total); return k && marked(ring[pos].addr, mark) ? k : 0; }
    for (uint32_t n = 1024; n >= 32; n /= 2) { // the element may start before the wrap, or cross it
        int k = pos < n ? chain(ring, pos, n, total) : 0;
        if (k && marked(ring[pos].addr, mark)) { if (pos + k > n) qsize = n; return k; }
        k = pos >= n ? chain(ring, pos - n, n, total) : 0;
        if (k && marked(ring[pos - n].addr, mark)) { pos -= n; qsize = n; return k; }
    }
    return 0;
}

static void freeRanges(int k) {
    uint32_t n = qsize ?: 1024;
    uint64_t gpa = ring[pos].addr, sum = 0, nonce = ((uint64_t)arc4random() << 32) | arc4random();
    id mem = guestMem(gpa, 4096);
    vzunmap_mailbox_t *m = (void *)bytes(mem);
    m->magic = VZUNMAP_MAGIC; m->nonce = nonce; m->n = k;
    for (int i = 0; i < k; i++) {
        desc_t *d = &ring[(pos + i) % n];
        m->r[i].gpa = d->addr; m->r[i].len = d->len; sum += d->len;
    }
    atomic_store(&m->state, VZ_REQUEST);
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    notify_set_state(token, vzunmap_state(gpa, nonce));
    notify_post(VZUNMAP_NOTIFY);
    uint32_t s;
    while ((s = atomic_load(&m->state)) == VZ_REQUEST || s == VZ_BUSY) {
        usleep(50);
        uint32_t want = VZ_REQUEST; // once BUSY, wait however long it takes: the pages are being freed
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 > 2 * NSEC_PER_SEC && atomic_compare_exchange_strong(&m->state, &want, VZ_CANCELLED)) {
            timeouts++;
            return;
        }
    }
    waitNs += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
    if (s == VZ_DONE) freed += sum; else failed++;
}

@interface Balloon : NSObject @end
@implementation Balloon
- (void)customVirtioConfiguration:(id)c didCreateDevice:(id)d { dev = d; MSG(void, id)(d, S("setDelegate:"), self); }
- (void)customVirtioDeviceDidAcceptDriverOk:(id)d {
    NSError *e = nil;
    uint32_t f = MSG(uint32_t, uint32_t, NSError **)(d, S("driverFeaturesAt:error:"), 0, &e);
    printf("guest driver ready, reporting %s\n", f >> F_REPORTING & 1 ? "on" : "off");
}
- (void)customVirtioDeviceWillReset:(id)d { ring = NULL; ringMem = nil; qsize = 0; }
- (void)customVirtioDevice:(id)d didReceiveNotificationForQueue:(id)q {
    int qi = MSG(uint16_t)(q, S("queueIndex"));
    for (id e; (e = MSG(id)(q, S("nextElement")));) {
        @autoreleasepool {
            if (qi == 2) {
                uint64_t total = MSG(uint64_t)(e, S("writeBuffersByteCount")), mark = 0xba11000000000000ull | arc4random();
                NSError *er = nil;
                MSG(BOOL, void *, uint64_t, NSError **)(e, S("writeData:length:error:"), &mark, 8, &er);
                reports++;
                int k = locate(total, mark);
                if (k) {
                    located += total;
                    for (int i = 0; i < k; i++) { desc_t *x = &ring[(pos + i) % (qsize ?: 1024)]; if (x->addr >= 4ull << 30) highBytes += x->len; }
                    if (useLib) freeRanges(k);
                    pos += k;
                    if (qsize) pos %= qsize;
                } else { unlocated++; ring = NULL; ringMem = nil; qsize = 0; }
            }
            MSG(void)(e, S("returnToQueue"));
        }
    }
}
@end

static void spin(double s) { [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:s]]; }

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 5) { fprintf(stderr, "usage: %s KERNEL INITRD lib|control PRESSURE_MIB|frag [ORDER [GUEST_MIB]]\n", argv[0]); return 2; }
        setvbuf(stdout, 0, _IOLBF, 0);
        useLib = !strcmp(argv[3], "lib");
        notify_register_check(VZUNMAP_NOTIFY, &token);
        uint64_t ram = (argc > 6 ? strtoull(argv[6], NULL, 0) : 2048) << 20, low = MIN(ram, 3ull << 30);
        part[parts].gpa = 0; part[parts++].len = low;
        if (ram > low) { part[parts].gpa = 4ull << 30; part[parts++].len = ram - low; }
        int fills = MAX(1, (int)(ram >> 31)); // 1500 MiB each, about 3/4 of guest RAM
        VZVirtualMachineConfiguration *c = [VZVirtualMachineConfiguration new];
        VZLinuxBootLoader *b = [[VZLinuxBootLoader alloc] initWithKernelURL:[NSURL fileURLWithPath:@(argv[1])]];
        b.initialRamdiskURL = [NSURL fileURLWithPath:@(argv[2])];
        b.commandLine = [@"console=hvc0 rdinit=/init quiet panic=1" stringByAppendingFormat:@" fills=%d%@%@", fills, strcmp(argv[4], "frag") ? @"" : @" fragtest", argc > 5 ? [NSString stringWithFormat:@" page_reporting.page_reporting_order=%s", argv[5]] : @""];
        c.bootLoader = b;
        c.CPUCount = 4;
        c.memorySize = ram;
        NSPipe *in = [NSPipe pipe], *out = [NSPipe pipe];
        VZVirtioConsoleDeviceSerialPortConfiguration *s = [[VZVirtioConsoleDeviceSerialPortConfiguration alloc] init];
        s.attachment = [[VZFileHandleSerialPortAttachment alloc] initWithFileHandleForReading:in.fileHandleForReading fileHandleForWriting:out.fileHandleForWriting];
        c.serialPorts = @[ s ];
        id x = [NSClassFromString(@"_VZCustomVirtioDeviceConfiguration") new];
        MSG(void, uint16_t)(x, S("setDeviceID:"), 5);
        MSG(void, uint8_t)(x, S("setPCIClassID:"), 0xff);
        MSG(void, uint16_t)(x, S("setVirtioQueueCount:"), 3); // inflate, deflate, reporting
        MSG(void, BOOL)(x, S("_setSupportsSaveRestore:"), NO);
        MSG(void, uint32_t, uint64_t)(x, S("setOptionalFeatures:atIndex:"), 1 | 1u << F_REPORTING, 0);
        Balloon *del = [Balloon new];
        MSG(void, id)(x, S("setProvider:"), MSG(id, id, id)([NSClassFromString(@"_VZCustomVirtioDeviceDelegateProvider") alloc], S("initWithDeviceQueue:delegate:"), dispatch_queue_create("balloon", NULL), del));
        MSG(void, id)(x, S("setDeviceSpecificConfiguration:"), MSG(id, id)([NSClassFromString(@"_VZVirtioGenericDeviceSpecificConfiguration") alloc], S("initWithConfigurationData:"), [NSMutableData dataWithLength:16]));
        MSG(void, id)(c, S("_setCustomVirtioDevices:"), @[ x ]);
        NSError *e = nil;
        if (![c validateWithError:&e]) { printf("%s\n", e.description.UTF8String); return 1; }
        NSString *list = @"pgrep -f com.apple.Virtualization.VirtualMachine.xpc";
        NSArray *before = [sh(list) componentsSeparatedByString:@"\n"];
        VZVirtualMachine *vm = [[VZVirtualMachine alloc] initWithConfiguration:c];
        [vm startWithCompletionHandler:^(NSError *e) { if (e) { printf("start: %s\n", e.description.UTF8String); exit(1); } }];
        NSMutableString *log = [NSMutableString new];
        out.fileHandleForReading.readabilityHandler = ^(NSFileHandle *h) {
            NSString *t = [[NSString alloc] initWithData:h.availableData encoding:NSISOLatin1StringEncoding];
            dispatch_async(dispatch_get_main_queue(), ^{ [log appendString:t]; });
        };
        BOOL (^wait)(NSString *, int) = ^BOOL(NSString *m, int secs) {
            for (int i = 0; i < secs * 4; i++) { if ([log containsString:m]) return YES; spin(.25); }
            printf("timeout waiting for %s\n--- guest log\n%s\n", m.UTF8String, log.UTF8String);
            return NO;
        };
        spin(1);
        for (NSString *p in [sh(list) componentsSeparatedByString:@"\n"]) if (![before containsObject:p]) vmpid = p.intValue; // the last new one
        // Linux reports about 2 s after memory is freed; wait until nothing new came for 5 s.
        void (^settle)(void) = ^{ for (uint64_t last = 0, quiet = 0, t = 0; quiet < 5 && t < 90; t++, last = reports) { spin(1); quiet = reports == last ? quiet + 1 : 0; } };
        if (!strcmp(argv[4], "frag")) {
            if (!wait(@"@FRAG", 60)) return 1;
            settle();
            uint64_t l0 = located, r0 = reports, t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            NSData *nl = [@"go\n" dataUsingEncoding:NSUTF8StringEncoding];
            [in.fileHandleForWriting writeData:nl];
            if (!wait(@"@HOLES", 60)) return 1;
            settle();
            printf("holes: %llu MiB in %llu reports, %.0f s; not located %llu, failed %llu, timeouts %llu, average wait %llu us\n", (located - l0) >> 20, reports - r0, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e9 - 5, unlocated, failed, timeouts, reports ? waitNs / reports / 1000 : 0);
            [in.fileHandleForWriting writeData:nl];
            wait(@"@FRAGDONE", 60);
            for (NSString *l in [log componentsSeparatedByString:@"\n"]) if ([l containsString:@"@"]) printf("guest: %s\n", l.UTF8String);
            [vm stopWithCompletionHandler:^(NSError *e) { exit(0); }];
            spin(10);
        }
        if (!wait(@"@LOADED", 120)) return 1;
        snap("after load with checksums");
        if (!wait(@"@READY", 60)) return 1;
        settle();
        printf("guest writes %d x 1500 MiB\n", fills);
        snap("guest wrote, freed");
        if (atoi(argv[4])) {
            printf("%s\n", sh([NSString stringWithFormat:@"./squeeze %s 10", argv[4]]).UTF8String);
            snap("after host pressure");
        }
        [in.fileHandleForWriting writeData:[@"go\n" dataUsingEncoding:NSUTF8StringEncoding]];
        if (!wait(@"@DONE", 60)) return 1;
        snap("guest wrote again");
        printf("reported at or above 4 GiB: %llu MiB\n", highBytes >> 20);
        for (NSString *l in [log componentsSeparatedByString:@"\n"]) if ([l containsString:@"@"] || [l containsString:@"FAIL"]) printf("guest: %s\n", l.UTF8String);
        printf("reports %llu, not located %llu, library: failed %llu, timeouts %llu, average wait %llu us\n", reports, unlocated, failed, timeouts, reports ? waitNs / reports / 1000 : 0);
        [vm stopWithCompletionHandler:^(NSError *e) { exit(0); }];
        spin(10);
    }
    return 1;
}
