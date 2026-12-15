// Headless persistent RFB client with a loopback control socket.
// It retains decoded frames for control clients but never creates a window or
// renders them locally.

#include "control_server.hpp"
#include "trace.hpp"
#include "viewer_client.hpp"

#include <cpp_helper.hpp>
#include <socket_helper.hpp>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

struct config : cpp_helper::empty_configure {
    const char* address;
    std::uint16_t port;
    std::vector<std::uint32_t> supported_encodings;
    bool view_only;
    std::string password;
    std::uint16_t control_port;
};

using client_type = rfb_trace::add_trace_recorder<
    rfb::viewer_client<cpp_helper::empty_configurable_class>>;

std::uint16_t parse_port(const char* text, const char* option) {
    std::size_t used{};
    auto value = std::stoul(text, &used);
    if (text[used] != '\0' || value == 0 || value > 65535)
        throw std::logic_error{std::string{option} + " must be in 1..65535"};
    return static_cast<std::uint16_t>(value);
}

std::string read_password_file(const char* path) {
    std::ifstream in{path};
    if (!in) throw std::runtime_error{"could not open password file"};
    std::string password;
    std::getline(in, password);
    if (!password.empty() && password.back() == '\r') password.pop_back();
    return password;
}

class rfb_client_service {
public:
    explicit rfb_client_service(config conf)
        : m_conf{std::move(conf)}, m_client{m_conf},
          m_control{m_conf.control_port, m_conf.address, m_conf.port, m_client} {
        m_client.request_framebuffer_update(0, 0, m_client.get_fb_width(),
                                            m_client.get_fb_height(), false);
    }

    int run() {
        while (m_control.poll_once()) {
            pollfd fd{m_client.get_socket(), POLLIN, 0};
            auto ready = socket_helper::poll_sockets(&fd, 1, 5);
            if (ready < 0) throw std::runtime_error{"RFB socket poll failed"};
            if (fd.revents & (POLLIN | POLLHUP)) {
                auto open = m_client.read_available_server_data();
                bool processed{};
                while (m_client.process_buffered_server_message()) {
                    processed = true;
                    if (m_client.is_frame_updated()) m_client.reset_frame_updated();
                }
                if (!open) {
                    if (m_client.has_buffered_server_data())
                        throw std::runtime_error{
                            "server closed with a truncated RFB message"};
                    throw rfb::connection_closed{"server closed the connection"};
                }
                if (processed) m_client.request_framebuffer_update();
            }
            if (fd.revents & (POLLERR | POLLHUP | POLLNVAL))
                throw rfb::connection_closed{"server closed the connection"};
        }
        m_client.release_remote_input();
        return 0;
    }

private:
    config m_conf;
    client_type m_client;
    rfb_control::control_server<client_type> m_control;
};

} // namespace

int main(int argc, const char* argv[]) {
    try {
        if (argc < 3) throw std::logic_error{
            "usage: rfb_client <host> <port> [encodings] "
            "[--password text|--password-file path] [--view-only] "
            "--control-port port"};
        const char* host = argv[1];
        auto port = parse_port(argv[2], "port");
        std::vector<std::uint32_t> encodings;
        std::string password;
        bool view_only{};
        std::uint16_t control_port{};
        for (int i = 3; i < argc; ++i) {
            std::string_view arg{argv[i]};
            if (arg == "--password" && i + 1 < argc) password = argv[++i];
            else if (arg == "--password-file" && i + 1 < argc)
                password = read_password_file(argv[++i]);
            else if (arg == "--view-only") view_only = true;
            else if (arg == "--control-port" && i + 1 < argc)
                control_port = parse_port(argv[++i], "control port");
            else {
                auto parsed = rfb::parse_encodings(arg);
                if (!parsed) throw std::logic_error{"unknown option or encoding"};
                for (auto value : *parsed) encodings.push_back(
                    rfb::to_big_endian(static_cast<std::uint32_t>(value)));
            }
        }
        if (!control_port)
            throw std::logic_error{"rfb_client requires --control-port"};
        if (encodings.empty()) encodings = {
            rfb::to_big_endian(50u), rfb::to_big_endian(16u), 0};
        encodings.push_back(rfb::to_big_endian(
            static_cast<std::uint32_t>(rfb::encoding::scale_ext)));
        encodings.push_back(rfb::to_big_endian(
            static_cast<std::uint32_t>(rfb::encoding::desktop_size)));
        config conf{.address = host, .port = port,
                    .supported_encodings = std::move(encodings),
                    .view_only = view_only, .password = std::move(password),
                    .control_port = control_port};
        return rfb_client_service{std::move(conf)}.run();
    } catch (const rfb::connection_closed& e) {
        std::cerr << e.what() << '\n'; return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n'; return 1;
    }
}
