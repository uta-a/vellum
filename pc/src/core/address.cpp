#include "address.h"

namespace qvdp {

bool IsLoopbackAddress(const std::string& address) {
    int octets[4] = {};
    int count = 0;
    size_t i = 0;
    while (true) {
        if (count == 4) {
            return false;  // 5 組目がある
        }
        int value = 0;
        int digits = 0;
        while (i < address.size() && address[i] >= '0' && address[i] <= '9') {
            value = value * 10 + (address[i] - '0');
            ++digits;
            ++i;
            if (digits > 3) {
                return false;
            }
        }
        if (digits == 0 || value > 255) {
            return false;
        }
        octets[count++] = value;
        if (i == address.size()) {
            break;
        }
        if (address[i] != '.') {
            return false;  // 空白や英字などが混ざっている
        }
        ++i;
    }
    if (count != 4) {
        return false;
    }
    return octets[0] == 127;
}

}  // namespace qvdp
