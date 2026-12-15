// Portable SDL2 RFB viewer. Unlike rfb_window_demo, this renderer keeps the
// decoded framebuffer in ordinary host memory and therefore needs no DRM node,
// dma-buf, HIP, or GPU-specific API.

#include "control_server.hpp"
#include "trace.hpp"
#include "viewer_client.hpp"

#include <cpp_helper.hpp>
#include <socket_helper.hpp>

#include <SDL.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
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

template<class T, void (*Destroy)(T*)>
using sdl_ptr = std::unique_ptr<T, decltype(Destroy)>;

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

std::uint32_t keycode_to_keysym(SDL_Keycode key, SDL_Keymod modifiers) {
    switch (key) {
    case SDLK_BACKSPACE: return 0xff08; case SDLK_TAB: return 0xff09;
    case SDLK_RETURN: return 0xff0d; case SDLK_PAUSE: return 0xff13;
    case SDLK_ESCAPE: return 0xff1b; case SDLK_HOME: return 0xff50;
    case SDLK_LEFT: return 0xff51; case SDLK_UP: return 0xff52;
    case SDLK_RIGHT: return 0xff53; case SDLK_DOWN: return 0xff54;
    case SDLK_PAGEUP: return 0xff55; case SDLK_PAGEDOWN: return 0xff56;
    case SDLK_END: return 0xff57; case SDLK_PRINTSCREEN: return 0xff61;
    case SDLK_INSERT: return 0xff63; case SDLK_MENU: return 0xff67;
    case SDLK_DELETE: return 0xffff; case SDLK_NUMLOCKCLEAR: return 0xff7f;
    case SDLK_CAPSLOCK: return 0xffe5; case SDLK_SCROLLLOCK: return 0xff14;
    case SDLK_KP_MULTIPLY: return 0xffaa; case SDLK_KP_PLUS: return 0xffab;
    case SDLK_KP_MINUS: return 0xffad; case SDLK_KP_PERIOD: return 0xffae;
    case SDLK_KP_DIVIDE: return 0xffaf; case SDLK_KP_ENTER: return 0xff8d;
    case SDLK_LSHIFT: return 0xffe1; case SDLK_RSHIFT: return 0xffe2;
    case SDLK_LCTRL: return 0xffe3; case SDLK_RCTRL: return 0xffe4;
    case SDLK_LALT: return 0xffe9; case SDLK_RALT: return 0xffea;
    case SDLK_LGUI: return 0xffeb; case SDLK_RGUI: return 0xffec;
    default: break;
    }
    if (key >= SDLK_F1 && key <= SDLK_F12)
        return 0xffbeu + static_cast<std::uint32_t>(key - SDLK_F1);
    if (key >= SDLK_KP_0 && key <= SDLK_KP_9)
        return 0xffb0u + static_cast<std::uint32_t>(key - SDLK_KP_0);

    // SDL keycodes for printable ASCII are lowercase/unshifted. RFB key events
    // carry keysyms, so apply the common US shift transformation here. Other
    // layouts still work for unmodified Unicode keycodes and control-port input.
    if (key >= SDLK_a && key <= SDLK_z) {
        bool upper = (modifiers & KMOD_SHIFT) != 0;
        return static_cast<std::uint32_t>((upper ? 'A' : 'a') + key - SDLK_a);
    }
    if (key >= 0x20 && key <= 0x7e) {
        if (modifiers & KMOD_SHIFT) {
            constexpr std::string_view plain{"`1234567890-=[]\\;',./"};
            constexpr std::string_view shifted{"~!@#$%^&*()_+{}|:\"<>?"};
            auto position = plain.find(static_cast<char>(key));
            if (position != std::string_view::npos)
                return static_cast<unsigned char>(shifted[position]);
        }
        return static_cast<std::uint32_t>(key);
    }
    // SDL encodes non-ASCII Unicode keycodes directly when the backend can
    // provide them. X11's Unicode keysym convention adds this prefix.
    if (key > 0 && static_cast<std::uint32_t>(key) <= 0x10ffff)
        return 0x01000000u | static_cast<std::uint32_t>(key);
    return 0;
}

class sdl_viewer {
public:
    explicit sdl_viewer(config conf)
        : m_conf{std::move(conf)}, m_client{m_conf},
          m_control{m_conf.control_port, m_conf.address, m_conf.port, m_client} {
        if (SDL_Init(SDL_INIT_VIDEO) != 0)
            throw std::runtime_error{std::string{"SDL_Init failed: "} + SDL_GetError()};
        m_sdl_initialized = true;
        create_window_and_renderer();
        resize_for_frame();
        m_client.request_framebuffer_update(0, 0, m_client.get_fb_width(),
                                            m_client.get_fb_height(), false);
        if (SDL_HasClipboardText() == SDL_TRUE) {
            if (auto* text = SDL_GetClipboardText()) {
                m_local_clipboard = text;
                SDL_free(text);
            }
        }
    }

    ~sdl_viewer() {
        try { release_input(); }
        catch (...) {} // Best effort only: destructors must not throw on disconnect.
        m_texture.reset();
        m_renderer.reset();
        m_window.reset();
        if (m_sdl_initialized) SDL_Quit();
    }

    int run() {
        while (m_running) {
            poll_events();
            if (!m_running || !m_control.poll_once()) break;
            poll_rfb();
            poll_clipboard();
            SDL_Delay(5);
        }
        return 0;
    }

private:
    void create_window_and_renderer() {
        auto width = std::max(1, m_client.get_fb_width());
        auto height = std::max(1, m_client.get_fb_height());
        m_window.reset(SDL_CreateWindow("LibRFB Viewer", SDL_WINDOWPOS_UNDEFINED,
            SDL_WINDOWPOS_UNDEFINED, width, height,
            SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI));
        if (!m_window)
            throw std::runtime_error{std::string{"SDL_CreateWindow failed: "} + SDL_GetError()};
        // A software renderer deliberately keeps this target independent of a
        // DRM render node. On Wayland SDL presents it through wl_shm; X11 and
        // other SDL backends use their corresponding CPU-backed path.
        m_renderer.reset(SDL_CreateRenderer(m_window.get(), -1, SDL_RENDERER_SOFTWARE));
        if (!m_renderer)
            throw std::runtime_error{std::string{"SDL_CreateRenderer failed: "} + SDL_GetError()};
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    }

    void resize_for_frame() {
        auto width = m_client.get_fb_width();
        auto height = m_client.get_fb_height();
        if (width <= 0 || height <= 0)
            throw std::runtime_error{"RFB server reported an empty framebuffer"};
        if (width == m_width && height == m_height && m_texture) return;
        m_texture.reset(SDL_CreateTexture(m_renderer.get(), SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_STREAMING, width, height));
        if (!m_texture)
            throw std::runtime_error{std::string{"SDL_CreateTexture failed: "} + SDL_GetError()};
        m_width = width;
        m_height = height;
        m_pixels.resize(static_cast<std::size_t>(width) * height * 4);
        SDL_SetWindowSize(m_window.get(), width, height);
    }

    void present() {
        resize_for_frame();
        m_client.get_rfb(m_pixels);
        if (SDL_UpdateTexture(m_texture.get(), nullptr, m_pixels.data(), m_width * 4) != 0)
            throw std::runtime_error{std::string{"SDL_UpdateTexture failed: "} + SDL_GetError()};
        SDL_RenderClear(m_renderer.get());
        if (SDL_RenderCopy(m_renderer.get(), m_texture.get(), nullptr, nullptr) != 0)
            throw std::runtime_error{std::string{"SDL_RenderCopy failed: "} + SDL_GetError()};
        SDL_RenderPresent(m_renderer.get());
    }

    void poll_rfb() {
        pollfd fd{m_client.get_socket(), POLLIN, 0};
        auto ready = socket_helper::poll_sockets(&fd, 1, 0);
        if (ready < 0) throw std::runtime_error{"RFB socket poll failed"};
        if (fd.revents & (POLLIN | POLLHUP)) {
            auto open = m_client.read_available_server_data();
            bool processed{};
            while (m_client.process_buffered_server_message()) {
                processed = true;
                if (m_client.is_frame_updated()) {
                    m_client.reset_frame_updated();
                    present();
                }
                std::string remote_clipboard;
                if (m_client.take_server_cut_text(remote_clipboard)) {
                    if (SDL_SetClipboardText(remote_clipboard.c_str()) == 0)
                        m_local_clipboard = std::move(remote_clipboard);
                }
            }
            if (!open) {
                if (m_client.has_buffered_server_data())
                    throw std::runtime_error{"server closed with a truncated RFB message"};
                throw rfb::connection_closed{"server closed the connection"};
            }
            if (processed) m_client.request_framebuffer_update();
        }
        if (fd.revents & (POLLERR | POLLHUP | POLLNVAL))
            throw rfb::connection_closed{"server closed the connection"};
    }

    void poll_events() {
        SDL_Event event{};
        while (SDL_PollEvent(&event)) {
            switch (event.type) {
            case SDL_QUIT: m_running = false; break;
            case SDL_WINDOWEVENT:
                if (event.window.event == SDL_WINDOWEVENT_FOCUS_LOST ||
                    event.window.event == SDL_WINDOWEVENT_LEAVE)
                    release_input();
                break;
            case SDL_KEYDOWN:
            case SDL_KEYUP: {
                auto physical = event.key.keysym.scancode;
                auto down = event.type == SDL_KEYDOWN;
                if (down && event.key.repeat) break;
                std::uint32_t keysym{};
                if (down) {
                    keysym = keycode_to_keysym(event.key.keysym.sym,
                                               static_cast<SDL_Keymod>(event.key.keysym.mod));
                    if (keysym) m_keysyms[physical] = keysym;
                } else {
                    auto it = m_keysyms.find(physical);
                    if (it == m_keysyms.end()) break;
                    keysym = it->second;
                    m_keysyms.erase(it);
                }
                if (keysym) m_client.send_key_event(static_cast<int>(keysym), down ? 1 : 0);
                break;
            }
            case SDL_MOUSEMOTION:
                send_pointer(event.motion.x, event.motion.y); break;
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP: {
                auto bit = button_bit(event.button.button);
                if (!bit) break;
                if (event.type == SDL_MOUSEBUTTONDOWN) m_buttons |= bit;
                else m_buttons &= ~bit;
                send_pointer(event.button.x, event.button.y);
                break;
            }
            case SDL_MOUSEWHEEL: {
                int x{}, y{};
                SDL_GetMouseState(&x, &y);
                auto wheel = event.wheel.y > 0 ? 1u << 3 : 1u << 4;
                for (int count = std::abs(event.wheel.y); count > 0; --count) {
                    send_pointer(x, y, m_buttons | wheel);
                    send_pointer(x, y);
                }
                break;
            }
            }
        }
    }

    static std::uint32_t button_bit(std::uint8_t button) {
        switch (button) {
        case SDL_BUTTON_LEFT: return 1u;
        case SDL_BUTTON_MIDDLE: return 2u;
        case SDL_BUTTON_RIGHT: return 4u;
        default: return 0;
        }
    }

    void send_pointer(int x, int y, std::optional<std::uint32_t> mask = {}) {
        int window_width{}, window_height{};
        SDL_GetWindowSize(m_window.get(), &window_width, &window_height);
        window_width = std::max(1, window_width);
        window_height = std::max(1, window_height);
        x = std::clamp(x * m_client.get_fb_width() / window_width,
                       0, m_client.get_fb_width() - 1);
        y = std::clamp(y * m_client.get_fb_height() / window_height,
                       0, m_client.get_fb_height() - 1);
        m_client.send_pointer_event(mask.value_or(m_buttons), x, y);
    }

    void release_input() {
        if (!m_sdl_initialized) return;
        m_client.release_remote_input();
        m_keysyms.clear();
        m_buttons = 0;
    }

    void poll_clipboard() {
        if (m_client.get_view_only() || SDL_HasClipboardText() != SDL_TRUE) return;
        auto* text = SDL_GetClipboardText();
        if (!text) return;
        std::string current{text};
        SDL_free(text);
        if (current != m_local_clipboard) {
            m_local_clipboard = current;
            m_client.send_cut_text(current);
        }
    }

    config m_conf;
    client_type m_client;
    rfb_control::control_server<client_type> m_control;
    bool m_sdl_initialized{};
    sdl_ptr<SDL_Window, SDL_DestroyWindow> m_window{nullptr, SDL_DestroyWindow};
    sdl_ptr<SDL_Renderer, SDL_DestroyRenderer> m_renderer{nullptr, SDL_DestroyRenderer};
    sdl_ptr<SDL_Texture, SDL_DestroyTexture> m_texture{nullptr, SDL_DestroyTexture};
    std::vector<std::uint8_t> m_pixels;
    std::map<SDL_Scancode, std::uint32_t> m_keysyms;
    std::string m_local_clipboard;
    int m_width{}, m_height{};
    std::uint32_t m_buttons{};
    bool m_running{true};
};

} // namespace

int main(int argc, const char* argv[]) {
    try {
        if (argc < 3) throw std::logic_error{
            "usage: rfb_window_sdl <host> <port> [encodings] "
            "[--password text|--password-file path] [--view-only] "
            "[--control-port port]"};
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
        return sdl_viewer{std::move(conf)}.run();
    } catch (const rfb::connection_closed& e) {
        std::cerr << e.what() << '\n'; return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n'; return 1;
    }
}
