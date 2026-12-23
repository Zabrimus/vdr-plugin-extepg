#include "macaddress.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <linux/ethtool.h>
#include <linux/if_packet.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <netdb.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string_view>
#include <vector>

namespace {

// Host und Port aus einer URL wie http://host:8080/pfad oder http://[::1]:8080
bool ParseUrl(std::string_view url, std::string& host, std::string& port) {
    std::string_view rest = url;
    port = "80";
    if (const auto scheme = rest.find("://"); scheme != std::string_view::npos) {
        if (rest.substr(0, scheme) == "https") {
            port = "443";
        }
        rest.remove_prefix(scheme + 3);
    }
    rest = rest.substr(0, rest.find_first_of("/?#"));
    if (const auto at = rest.rfind('@'); at != std::string_view::npos) {
        rest.remove_prefix(at + 1);
    }

    if (rest.starts_with('[')) {
        const auto close = rest.find(']');
        if (close == std::string_view::npos) {
            return false;
        }
        host = rest.substr(1, close - 1);
        rest.remove_prefix(close + 1);
        if (rest.starts_with(':')) {
            port = rest.substr(1);
        }
    } else {
        const auto colon = rest.find(':');
        host = rest.substr(0, colon);
        if (colon != std::string_view::npos) {
            port = rest.substr(colon + 1);
        }
    }
    return !host.empty() && !port.empty();
}

// lokale Adresse, die der Kernel für Verbindungen zum Server wählt. connect() auf einen UDP-Socket sendet nichts,
// es legt nur Route und Absenderadresse fest.
bool LocalAddressTowards(const std::string& host, const std::string& port, sockaddr_storage& local) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* result = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &result) != 0) {
        return false;
    }

    bool found = false;
    for (const addrinfo* ai = result; ai != nullptr && !found; ai = ai->ai_next) {
        const int fd = socket(ai->ai_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            continue;
        }
        socklen_t len = sizeof(local);
        found = connect(fd, ai->ai_addr, ai->ai_addrlen) == 0
                && getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len) == 0;
        close(fd);
    }
    freeaddrinfo(result);
    return found;
}

bool SameAddress(const sockaddr* a, const sockaddr_storage& b) {
    if (a == nullptr || a->sa_family != b.ss_family) {
        return false;
    }
    if (a->sa_family == AF_INET) {
        return reinterpret_cast<const sockaddr_in*>(a)->sin_addr.s_addr
               == reinterpret_cast<const sockaddr_in*>(&b)->sin_addr.s_addr;
    }
    if (a->sa_family == AF_INET6) {
        return std::memcmp(&reinterpret_cast<const sockaddr_in6*>(a)->sin6_addr,
                           &reinterpret_cast<const sockaddr_in6*>(&b)->sin6_addr, sizeof(in6_addr)) == 0;
    }
    return false;
}

std::string FormatMac(const unsigned char* a) {
    return std::format("{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}", a[0], a[1], a[2], a[3], a[4], a[5]);
}

// Namen der Schnittstellen mit dieser MAC-Adresse (aa:bb:cc:dd:ee:ff). Mehrere z.B. bei einer Bridge, die die MAC
// ihrer Netzwerkkarte übernimmt.
std::vector<std::string> InterfacesWithMac(const std::string& mac) {
    std::vector<std::string> names;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) {
        return names;
    }

    for (const ifaddrs* ifa = list; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_PACKET) {
            continue;
        }
        const auto* ll = reinterpret_cast<const sockaddr_ll*>(ifa->ifa_addr);
        if (ll->sll_halen == 6 && FormatMac(ll->sll_addr) == mac) {
            names.emplace_back(ifa->ifa_name);
        }
    }
    freeifaddrs(list);
    return names;
}

// Wake-on-LAN-Zustand einer Schnittstelle, siehe DetectWakeOnLan
std::string WakeOnLanOf(const std::string& ifname) {
    if (ifname.empty() || ifname.size() >= IFNAMSIZ) {
        return {};
    }
    // nur echte Geräte; virtuelle Schnittstellen (Bridge, veth, ...) haben kein device und können nicht wecken
    std::error_code ec;
    if (!std::filesystem::exists("/sys/class/net/" + ifname + "/device", ec)) {
        return {};
    }

    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return {};
    }

    ethtool_wolinfo wol{};
    wol.cmd = ETHTOOL_GWOL;
    ifreq ifr{};
    std::memcpy(ifr.ifr_name, ifname.c_str(), ifname.size());
    ifr.ifr_data = reinterpret_cast<char*>(&wol);
    const int rc = ioctl(fd, SIOCETHTOOL, &ifr);
    const int err = errno;
    close(fd);

    if (rc != 0) {
        // Treiber ohne Wake-on-LAN (z.B. viele virtuelle Karten) antworten mit EOPNOTSUPP
        if (err == EOPNOTSUPP) {
            return "unsupported";
        }
        // meist EPERM (keine Root-Rechte): Weckfähigkeit des Geräts aus sysfs. Die Datei gibt es nur bei Geräten,
        // die wecken können; virtuelle Karten haben keine.
        std::ifstream wakeup("/sys/class/net/" + ifname + "/device/power/wakeup");
        std::string value;
        if (wakeup >> value) {
            if (value == "enabled") {
                return "on";
            }
            if (value == "disabled") {
                return "off";
            }
        }
        return {};
    }
    if ((wol.wolopts & WAKE_MAGIC) != 0) {
        return "on";
    }
    return (wol.supported & WAKE_MAGIC) != 0 ? "off" : "unsupported";
}

} // namespace

std::string DetectMacAddress(const std::string& serverUrl) {
    std::string host;
    std::string port;
    sockaddr_storage local{};
    if (!ParseUrl(serverUrl, host, port) || !LocalAddressTowards(host, port, local)) {
        return {};
    }

    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) {
        return {};
    }

    // 1. Schnittstelle mit der lokalen Adresse suchen
    std::string ifname;
    for (const ifaddrs* ifa = list; ifa != nullptr; ifa = ifa->ifa_next) {
        if (SameAddress(ifa->ifa_addr, local)) {
            ifname = ifa->ifa_name;
            if ((ifa->ifa_flags & IFF_LOOPBACK) != 0) {
                ifname.clear(); // Server auf demselben Rechner: kein WOL möglich
            }
            break;
        }
    }

    // 2. Hardware-Adresse dieser Schnittstelle (AF_PACKET-Eintrag mit demselben Namen)
    std::string mac;
    if (!ifname.empty()) {
        for (const ifaddrs* ifa = list; ifa != nullptr; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_PACKET || ifname != ifa->ifa_name) {
                continue;
            }
            const auto* ll = reinterpret_cast<const sockaddr_ll*>(ifa->ifa_addr);
            if (ll->sll_halen == 6) {
                mac = FormatMac(ll->sll_addr);
            }
            break;
        }
    }
    freeifaddrs(list);

    return mac == "00:00:00:00:00:00" ? std::string() : mac;
}

std::string DetectWakeOnLan(const std::string& mac) {
    // die erste Schnittstelle mit Ergebnis; eine Bridge hat keins, die Netzwerkkarte dahinter schon
    for (const auto& ifname : mac.empty() ? std::vector<std::string>() : InterfacesWithMac(mac)) {
        if (auto state = WakeOnLanOf(ifname); !state.empty()) {
            return state;
        }
    }
    return {};
}

std::string NormalizeMacAddress(const std::string& mac) {
    std::string result;
    for (std::size_t i = 0; i < mac.size(); ++i) {
        const char c = mac[i];
        if ((i % 3) == 2) {
            if (c != ':' && c != '-') {
                return {};
            }
            result += ':';
        } else {
            if (!std::isxdigit(static_cast<unsigned char>(c))) {
                return {};
            }
            result += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return result.size() == 17 ? result : std::string();
}
