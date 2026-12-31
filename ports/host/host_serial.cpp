// Host port: a serial line for serial provisioning, as a pseudo-terminal
// (Config::serial_pty). A provisioning tool opens the path the simulator
// prints (/dev/pts/N) as it would a board's USB serial port.
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "host_port.h"

namespace sysmaker::host {

namespace {

class HostSerial : public port::Serial {
public:
    bool start() override
    {
        master_ = posix_openpt(O_RDWR | O_NOCTTY);
        if (master_ < 0 || grantpt(master_) != 0 || unlockpt(master_) != 0) {
            return false;
        }
        path_ = ptsname(master_);
        // Raw, without echo, as a USB serial port is; kept open so reads
        // don't fail while no tool has it open.
        slave_ = open(path_.c_str(), O_RDWR | O_NOCTTY);
        termios raw{};
        if (slave_ >= 0 && tcgetattr(slave_, &raw) == 0) {
            cfmakeraw(&raw);
            tcsetattr(slave_, TCSANOW, &raw);
        }
        printf("Serial provisioning on %s\n", path_.c_str());
        fflush(stdout);
        return true;
    }

    bool read_line(std::string &line, uint32_t ms) override
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (true) {
            const size_t end = buffer_.find('\n');
            if (end != std::string::npos) {
                line = buffer_.substr(0, end);
                buffer_.erase(0, end + 1);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                return true;
            }
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
            if (left.count() <= 0) {
                return false;
            }
            pollfd p{master_, POLLIN, 0};
            if (poll(&p, 1, static_cast<int>(left.count())) <= 0) {
                continue;
            }
            char data[512];
            const ssize_t n = read(master_, data, sizeof data);
            if (n > 0) {
                buffer_.append(data, static_cast<size_t>(n));
                if (buffer_.size() > 65536) {
                    buffer_.clear();  // no line is that long
                }
            }
        }
    }

    void write_line(std::string_view line) override
    {
        std::string out(line);
        out += '\n';
        size_t at = 0;
        while (at < out.size()) {
            const ssize_t n = write(master_, out.data() + at, out.size() - at);
            if (n <= 0) {
                return;
            }
            at += static_cast<size_t>(n);
        }
    }

private:
    int master_ = -1;
    int slave_ = -1;
    std::string path_;
    std::string buffer_;
};

}  // namespace

port::Serial *serial()
{
    static HostSerial serial;
    return &serial;
}

}  // namespace sysmaker::host
