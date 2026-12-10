#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <pthread/qos.h>
#include <unistd.h>

#include "platform/os_util.h"

namespace qvdp {

bool BeginHighResTimer() {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    return true;
}

void EndHighResTimer() {}

std::string LocalComputerName() {
    @autoreleasepool {
        CFStringRef cfName = SCDynamicStoreCopyComputerName(nullptr, nullptr);
        if (cfName != nullptr) {
            NSString* nsName = (__bridge_transfer NSString*)cfName;
            const char* utf8 = [nsName UTF8String];
            if (utf8 != nullptr && utf8[0] != '\0') {
                return std::string(utf8);
            }
        }
    }
    char buf[256] = {};
    if (gethostname(buf, sizeof(buf) - 1) == 0 && buf[0] != '\0') {
        return std::string(buf);
    }
    return std::string();
}

uint8_t LocalOsKind() { return kOsKindMacOS; }

}  // namespace qvdp
