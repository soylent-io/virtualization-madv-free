// Custom virtio balloon in the host app, on macOS 26's private _VZCustomVirtioDevice API.
// The guest writes 1500 MiB, the balloon takes 1400 MiB, host pressure is applied, then the
// balloon deflates and the guest writes again.
//   none      no inflate
//   reusable  madvise(MADV_FREE_REUSABLE) per 4 KiB page, MADV_FREE_REUSE on deflate
//   free      madvise(MADV_FREE) per 4 KiB page
//   builtin   VZ's own balloon device
// The target is fixed in the initial device config and the guest rebinds its driver to inflate:
// updateDeviceSpecificConfiguration: crashes the VM service on 26.7.3 (dispatch_sync deadlock).
// Needs com.apple.private.virtualization, so AMFI must be off. Run it with run.sh.
// usage: cball KERNEL INITRD none|reusable|free|builtin PRESSURE_MIB
#import <Virtualization/Virtualization.h>
#import <objc/message.h>
#include <sys/mman.h>
#define MSG(R, ...) ((R (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define S(x) NSSelectorFromString(@x)
static NSString *mode;
static id dev;
static char *ram;
static uint64_t inflated, deflated, errs;
static int lasterr;
static pid_t vmpid;
static uint8_t *gone;
#define RAM (2048ull << 20)
#define TARGET (1400ull << 20 >> 12)
static NSString *sh(NSString *c) {
    FILE *f = popen(c.UTF8String, "r");
    char b[512];
    NSMutableString *o = [NSMutableString new];
    while (fgets(b, 512, f))
        [o appendString:@(b)];
    pclose(f);
    return [o stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
}
static NSString *fp(pid_t p) {
    return sh([NSString
        stringWithFormat:@"footprint %d 2>/dev/null | grep -o 'Footprint: [0-9.]* [KMG]B' | head -1 | cut -d' ' -f2-",
                         p]);
}
static void snap(const char *w) {
    size_t in = 0, mod = 0, n = 0;
    if (ram) {
        for (uint64_t i = 0; i < RAM >> 12; i++)
            if (gone[i]) {
                char v = 0;
                n++;
                if (!mincore(ram + (i << 12), 4096, &v)) {
                    in += v & 1;
                    mod += !!(v & (MINCORE_MODIFIED | MINCORE_MODIFIED_OTHER));
                }
            }
    }
    printf("%-26s VM %s | host app %s | ballooned %zu incore %zu modified %zu\n", w, fp(vmpid).UTF8String,
           fp(getpid()).UTF8String, n, in, mod);
}
@interface D : NSObject
@end
@implementation D
- (void)customVirtioConfiguration:(id)c didCreateDevice:(id)d {
    dev = d;
    MSG(void, id)(d, S("setDelegate:"), self);
}
- (void)customVirtioDeviceDidAcceptDriverOk:(id)d {
    NSError *e = nil;
    printf("DRIVER_OK features 0x%x\n", MSG(uint32_t, uint32_t, NSError **)(d, S("driverFeaturesAt:error:"), 0, &e));
}
- (void)customVirtioDeviceWillReset:(id)d {
    ram = 0;
}
- (void)q:(id)q {
    if (!ram) {
        id m = MSG(id, uint64_t, uint64_t)(dev, S("guestMemoryAtPhysicalAddress:length:"), 0, RAM);
        printf("mapping: %s\n", m ? object_getClassName(m) : "nil");
        if (!m)
            exit(1);
        static id keep;
        keep = m;
        ram = (char *)MSG(void *)(m, S("mutableBytes"));
    }
    int qi = MSG(uint16_t)(q, S("queueIndex"));
    id e;
    while ((e = MSG(id)(q, S("nextElement")))) {
        size_t n = MSG(uint64_t)(e, S("readBuffersAvailableByteCount"));
        NSError *er = nil;
        NSData *d = MSG(id, uint64_t, NSError **)(e, S("readBytes:error:"), n, &er);
        const uint32_t *p = d.bytes;
        for (size_t i = 0; i < n / 4; i++) {
            if (p[i] >= RAM >> 12) {
                errs++;
                continue;
            }
            char *a = ram + ((uint64_t)p[i] << 12);
            int r = 0;
            if (qi == 0) {
                gone[p[i]] = 1;
                inflated++;
                r = madvise(a, 4096, [mode isEqual:@"free"] ? MADV_FREE : MADV_FREE_REUSABLE);
            } else {
                gone[p[i]] = 0;
                deflated++;
                if ([mode isEqual:@"reusable"])
                    r = madvise(a, 4096, MADV_FREE_REUSE);
            }
            if (r) {
                errs++;
                lasterr = errno;
            }
        }
        MSG(void)(e, S("returnToQueue"));
    }
}
- (void)customVirtioDevice:(id)d didReceiveNotificationForQueue:(id)q {
    [self q:q];
}
- (BOOL)respondsToSelector:(SEL)s {
    BOOL r = [super respondsToSelector:s];
    if (!r && strstr(sel_getName(s), "Virtio"))
        printf("  not implemented: %s\n", sel_getName(s));
    return r;
}
@end
static void spin(double s) { [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:s]]; }
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 5) {
            fprintf(stderr, "usage: %s KERNEL INITRD none|reusable|free|builtin PRESSURE_MIB\n", argv[0]);
            return 2;
        }
        setvbuf(stdout, 0, _IOLBF, 0);
        mode = @(argv[3]);
        gone = calloc(RAM >> 12, 1);
        VZVirtualMachineConfiguration *c = [VZVirtualMachineConfiguration new];
        VZLinuxBootLoader *b = [[VZLinuxBootLoader alloc] initWithKernelURL:[NSURL fileURLWithPath:@(argv[1])]];
        b.initialRamdiskURL = [NSURL fileURLWithPath:@(argv[2])];
        b.commandLine = @"console=hvc0 rdinit=/init quiet panic=1";
        c.bootLoader = b;
        c.CPUCount = 2;
        c.memorySize = RAM;
        NSPipe *in = [NSPipe pipe], *out = [NSPipe pipe];
        VZVirtioConsoleDeviceSerialPortConfiguration *s = [[VZVirtioConsoleDeviceSerialPortConfiguration alloc] init];
        s.attachment = [[VZFileHandleSerialPortAttachment alloc] initWithFileHandleForReading:in.fileHandleForReading
                                                                         fileHandleForWriting:out.fileHandleForWriting];
        c.serialPorts = @[ s ];
        D *del = [D new];
        id x = [NSClassFromString(@"_VZCustomVirtioDeviceConfiguration") new];
        MSG(void, uint16_t)(x, S("setDeviceID:"), 5);
        MSG(void, uint8_t)(x, S("setPCIClassID:"), 0xff);
        MSG(void, uint16_t)(x, S("setVirtioQueueCount:"), 2);
        MSG(void, BOOL)(x, S("_setSupportsSaveRestore:"), NO);
        MSG(void, uint32_t, uint64_t)(x, S("setOptionalFeatures:atIndex:"), 1, 0);
        MSG(void, id)(x, S("setProvider:"),
                      MSG(id, id, id)([NSClassFromString(@"_VZCustomVirtioDeviceDelegateProvider") alloc],
                                      S("initWithDeviceQueue:delegate:"), dispatch_get_main_queue(), del));
        uint32_t z[4] = {TARGET, 0, 0, 0};
        MSG(void, id)(x, S("setDeviceSpecificConfiguration:"),
                      MSG(id, id)([NSClassFromString(@"_VZVirtioGenericDeviceSpecificConfiguration") alloc],
                                  S("initWithConfigurationData:"), [NSData dataWithBytes:z length:16]));
        BOOL bi = [mode isEqual:@"builtin"];
        if (bi)
            c.memoryBalloonDevices = @[ [[VZVirtioTraditionalMemoryBalloonDeviceConfiguration alloc] init] ];
        else
            MSG(void, id)(c, S("_setCustomVirtioDevices:"), @[ x ]);
        NSError *e = nil;
        if (![c validateWithError:&e]) {
            printf("validate %s\n", e.description.UTF8String);
            return 1;
        }
        NSSet *before = [NSSet setWithArray:[sh(@"pgrep -f com.apple.Virtualization.VirtualMachine.xpc")
                                                componentsSeparatedByString:@"\n"]];
        VZVirtualMachine *vm = [[VZVirtualMachine alloc] initWithConfiguration:c];
        [vm startWithCompletionHandler:^(NSError *e) {
          printf("start %s\n", e ? e.description.UTF8String : "ok");
        }];
        __block NSMutableString *log = [NSMutableString new];
        out.fileHandleForReading.readabilityHandler = ^(NSFileHandle *h) {
          NSString *t = [[NSString alloc] initWithData:h.availableData encoding:NSISOLatin1StringEncoding];
          dispatch_async(dispatch_get_main_queue(), ^{
            [log appendString:t];
            printf("[guest] %s", t.UTF8String);
          });
        };
        BOOL (^wait)(NSString *, int) = ^BOOL(NSString *m, int secs) {
          for (int i = 0; i < secs * 4; i++) {
              if ([log containsString:m])
                  return YES;
              spin(.25);
          }
          printf("timeout waiting for %s\n", m.UTF8String);
          return NO;
        };
        void (^say)(NSString *) = ^(NSString *t) {
          [in.fileHandleForWriting writeData:[t dataUsingEncoding:NSUTF8StringEncoding]];
        };
        if (!wait(@"@READY", 40))
            return 1;
        for (NSString *p in
             [sh(@"pgrep -f com.apple.Virtualization.VirtualMachine.xpc") componentsSeparatedByString:@"\n"])
            if (![before containsObject:p])
                vmpid = p.intValue;
        spin(2);
        snap("guest wrote 1500 MiB");
        if (![mode isEqual:@"none"]) {
            inflated = deflated = 0;
            say(@"inflate\n");
            if (bi) {
                spin(1);
                ((VZVirtioTraditionalMemoryBalloonDevice *)vm.memoryBalloonDevices[0]).targetVirtualMachineMemorySize =
                    RAM - (1400ull << 20);
                spin(15);
            } else
                for (int i = 0; i < 120 && inflated < TARGET; i++)
                    spin(.25);
            printf("inflated %llu/%llu pages, errors %llu (errno %d)\n", inflated, TARGET, errs, lasterr);
            snap("inflated");
            say(@"mem\n");
            spin(1);
        }
        printf("%s\n", sh([NSString stringWithFormat:@"./squeeze %s 15", argv[4]]).UTF8String);
        spin(1);
        snap("after host pressure");
        if (![mode isEqual:@"none"]) {
            say(@"deflate\n");
            wait(@"@DEFLATED", 60);
            printf("deflated %llu pages, errors %llu\n", deflated, errs);
        }
        say(@"go\n");
        wait(@"@DONE", 60);
        snap("guest wrote again");
        [vm stopWithCompletionHandler:^(NSError *e) {
          exit(0);
        }];
        spin(10);
    }
    return 0;
}
