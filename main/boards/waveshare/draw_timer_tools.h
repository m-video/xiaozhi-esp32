#pragma once

// Herramientas MCP extra para ESP32-S3-Touch-LCD-1.54:
//   self.draw.pixel_art  -> dibuja pixel art (16x16) encima de los ojos
//   self.draw.clear      -> borra el dibujo
//   self.timer.set       -> temporizador que avisa al cumplirse
//   self.timer.cancel_all-> cancela todos los temporizadores

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>

#include "application.h"
#include "display/display.h"
#include "mcp_server.h"

#define DRAW_TIMER_TAG "DrawTimerTools"

class DrawTimerTools {
public:
    static void Register(Display* display) {
        display_ = display;
        auto& mcp = McpServer::GetInstance();

        mcp.AddTool(
            "self.draw.pixel_art",
            "Draw a 16x16 pixel art on screen, on top of the animated eyes. "
            "'rows' has exactly 16 rows of 16 characters separated by '|'. "
            "'.' is transparent, '0'-'9' are palette indexes. "
            "'palette' is up to 10 comma-separated hex colors, e.g. '#FF0000,#00FF00'. "
            "'seconds' is how long it stays visible (0 = until self.draw.clear).",
            PropertyList({
                Property("rows", kPropertyTypeString),
                Property("palette", kPropertyTypeString),
                Property("seconds", kPropertyTypeInteger, 0, 3600),
            }),
            [](const PropertyList& p) -> ReturnValue {
                return DrawPixelArt(p["rows"].value<std::string>(),
                                    p["palette"].value<std::string>(),
                                    p["seconds"].value<int>());
            });

        mcp.AddTool(
            "self.draw.clear",
            "Remove the pixel art drawn on screen.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                ClearDrawing();
                return true;
            });

        mcp.AddTool(
            "self.timer.set",
            "Set a timer. When it finishes, the device shows an alert with the message.",
            PropertyList({
                Property("seconds", kPropertyTypeInteger, 1, 86400),
                Property("message", kPropertyTypeString),
            }),
            [](const PropertyList& p) -> ReturnValue {
                return SetTimer(p["seconds"].value<int>(), p["message"].value<std::string>());
            });

        mcp.AddTool(
            "self.timer.cancel_all",
            "Cancel all active timers.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                CancelAllTimers();
                return true;
            });
    }

private:
    struct TimerMsg {
        std::string text;
        esp_timer_handle_t handle;
    };

    inline static Display* display_ = nullptr;
    inline static lv_obj_t* canvas_ = nullptr;
    inline static uint8_t* canvas_buf_ = nullptr;
    inline static uint32_t draw_gen_ = 0;  // invalida auto-borrados antiguos
    inline static std::vector<esp_timer_handle_t> timers_;
    inline static std::mutex mutex_;
    inline static lv_obj_t* card_ = nullptr;  // tarjeta de aviso del temporizador

    static constexpr int kSize = 240;
    static constexpr int kGrid = 16;
    static constexpr int kCell = kSize / kGrid;  // 15 px

    static bool ParseHex(const std::string& s, uint32_t& out) {
        if (s.size() != 7 || s[0] != '#') return false;
        for (size_t i = 1; i < 7; i++) {
            if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
        }
        out = static_cast<uint32_t>(std::strtoul(s.c_str() + 1, nullptr, 16));
        return true;
    }

    static bool EnsureCanvas() {
        if (canvas_) return true;
        const size_t bytes = kSize * kSize * 4;  // ARGB8888
        canvas_buf_ = static_cast<uint8_t*>(
            heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!canvas_buf_) return false;

        DisplayLockGuard lock(display_);
        // lv_layer_top() queda por encima de todo, incluidos los ojos (GIF)
        canvas_ = lv_canvas_create(lv_layer_top());
        lv_canvas_set_buffer(canvas_, canvas_buf_, kSize, kSize, LV_COLOR_FORMAT_ARGB8888);
        lv_obj_set_pos(canvas_, 0, 0);
        lv_obj_add_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
        return true;
    }

    static ReturnValue DrawPixelArt(const std::string& rows_str,
                                    const std::string& palette_str,
                                    int seconds) {
        // Separar filas por '|'
        std::vector<std::string> rows;
        size_t start = 0;
        while (true) {
            size_t pos = rows_str.find('|', start);
            rows.push_back(rows_str.substr(start, pos == std::string::npos ? std::string::npos : pos - start));
            if (pos == std::string::npos) break;
            start = pos + 1;
        }
        if (rows.size() != kGrid) return std::string("Se necesitan exactamente 16 filas separadas por '|'");
        for (auto& r : rows) {
            if (r.size() != kGrid) return std::string("Cada fila debe tener 16 caracteres");
            for (char c : r) {
                if (c != '.' && !std::isdigit(static_cast<unsigned char>(c))) {
                    return std::string("Solo se permiten '.' y dígitos 0-9");
                }
            }
        }

        // Paleta
        std::vector<uint32_t> palette;
        start = 0;
        while (start <= palette_str.size() && !palette_str.empty()) {
            size_t pos = palette_str.find(',', start);
            std::string tok = palette_str.substr(start, pos == std::string::npos ? std::string::npos : pos - start);
            uint32_t color = 0;
            if (!ParseHex(tok, color)) return std::string("Color inválido, usa formato #RRGGBB");
            palette.push_back(color);
            if (pos == std::string::npos) break;
            start = pos + 1;
        }
        if (palette.empty() || palette.size() > 10) return std::string("La paleta necesita entre 1 y 10 colores");

        for (auto& r : rows) {
            for (char c : r) {
                if (c != '.' && static_cast<size_t>(c - '0') >= palette.size()) {
                    return std::string("La cuadrícula usa un índice que no existe en la paleta");
                }
            }
        }

        if (!EnsureCanvas()) return std::string("Sin memoria PSRAM para el lienzo");

        {
            std::lock_guard<std::mutex> g(mutex_);
            DisplayLockGuard lock(display_);
            lv_canvas_fill_bg(canvas_, lv_color_black(), LV_OPA_TRANSP);
            for (int r = 0; r < kGrid; r++) {
                for (int c = 0; c < kGrid; c++) {
                    char ch = rows[r][c];
                    if (ch == '.') continue;
                    lv_color_t col = lv_color_hex(palette[ch - '0']);
                    for (int y = 0; y < kCell; y++) {
                        for (int x = 0; x < kCell; x++) {
                            lv_canvas_set_px(canvas_, c * kCell + x, r * kCell + y, col, LV_OPA_COVER);
                        }
                    }
                }
            }
            lv_obj_remove_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_invalidate(canvas_);
            draw_gen_++;
        }

        if (seconds > 0) ScheduleAutoClear(seconds, draw_gen_);
        return std::string("Dibujo mostrado");
    }

    static void ClearDrawing() {
        std::lock_guard<std::mutex> g(mutex_);
        draw_gen_++;
        if (!canvas_) return;
        DisplayLockGuard lock(display_);
        lv_obj_add_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
    }

    struct ClearArg {
        uint32_t gen;
        esp_timer_handle_t handle;
    };

    static void ScheduleAutoClear(int seconds, uint32_t gen) {
        auto* arg = new ClearArg{gen, nullptr};
        esp_timer_create_args_t args = {};
        args.callback = [](void* a) {
            auto* ca = static_cast<ClearArg*>(a);
            uint32_t gen_now;
            {
                std::lock_guard<std::mutex> g(mutex_);
                gen_now = draw_gen_;
            }
            if (ca->gen == gen_now) ClearDrawing();
            delete ca;
        };
        args.arg = arg;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "draw_clear";
        esp_timer_handle_t h;
        if (esp_timer_create(&args, &h) != ESP_OK) {
            delete arg;
            return;
        }
        esp_timer_start_once(h, static_cast<uint64_t>(seconds) * 1000000ULL);
        // Se libera solo al disparar; no se guarda en timers_
    }


    // Tarjeta de aviso: fondo oscuro, acento ámbar, fade-in y cierre automático o al tocar
    static void ShowTimerCard(const std::string& text) {
        DisplayLockGuard lock(display_);
        if (card_) lv_obj_delete(card_);

        const uint32_t kAccent = 0xFFB84D;
        const uint32_t kCard = 0x1B1F2A;
        const uint32_t kBorder = 0x3A4256;
        const uint32_t kMuted = 0x7A8399;

        lv_obj_t* scr = lv_layer_top();
        card_ = lv_obj_create(scr);
        lv_obj_set_size(card_, 196, LV_SIZE_CONTENT);
        lv_obj_center(card_);
        lv_obj_set_style_bg_color(card_, lv_color_hex(kCard), 0);
        lv_obj_set_style_bg_opa(card_, LV_OPA_90, 0);
        lv_obj_set_style_radius(card_, 22, 0);
        lv_obj_set_style_border_width(card_, 2, 0);
        lv_obj_set_style_border_color(card_, lv_color_hex(kBorder), 0);
        lv_obj_set_style_shadow_width(card_, 24, 0);
        lv_obj_set_style_shadow_color(card_, lv_color_black(), 0);
        lv_obj_set_style_pad_all(card_, 14, 0);
        lv_obj_set_style_pad_row(card_, 8, 0);
        lv_obj_set_flex_flow(card_, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(card_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_flag(card_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(card_, LV_OBJ_FLAG_CLICKABLE);

        // Si la tarjeta se borra (tocar, auto-cierre o nueva alerta), limpiar el puntero
        lv_obj_add_event_cb(card_, [](lv_event_t* e) {
            if (lv_event_get_code(e) == LV_EVENT_DELETE) card_ = nullptr;
        }, LV_EVENT_DELETE, nullptr);
        lv_obj_add_event_cb(card_, [](lv_event_t* e) {
            if (card_) lv_obj_delete(card_);
        }, LV_EVENT_CLICKED, nullptr);

        // Barra de acento
        lv_obj_t* bar = lv_obj_create(card_);
        lv_obj_set_size(bar, 44, 4);
        lv_obj_set_style_bg_color(bar, lv_color_hex(kAccent), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(bar, 2, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);

        // Título
        lv_obj_t* title = lv_label_create(card_);
        lv_label_set_text(title, "TEMPORIZADOR");
        lv_obj_set_style_text_color(title, lv_color_hex(kAccent), 0);

        // Mensaje
        lv_obj_t* msg = lv_label_create(card_);
        lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(msg, 168);
        lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(msg, lv_color_white(), 0);
        lv_label_set_text(msg, text.c_str());

        // Pie
        lv_obj_t* hint = lv_label_create(card_);
        lv_label_set_text(hint, "Toca para cerrar");
        lv_obj_set_style_text_color(hint, lv_color_hex(kMuted), 0);

        lv_obj_fade_in(card_, 300, 0);
        lv_obj_delete_delayed(card_, 12000);
    }

    static ReturnValue SetTimer(int seconds, const std::string& message) {
        if (seconds <= 0) return std::string("Duración inválida");
        auto* msg = new TimerMsg{message.empty() ? std::string("Tiempo cumplido") : message, nullptr};

        esp_timer_create_args_t args = {};
        args.callback = [](void* a) {
            auto* m = static_cast<TimerMsg*>(a);
            std::string text = m->text;
            esp_timer_handle_t h = m->handle;
            delete m;
            // Pasar al hilo principal: Alert toca la UI
            Application::GetInstance().Schedule([text, h]() {
                ShowTimerCard(text);
                std::lock_guard<std::mutex> g(mutex_);
                for (auto it = timers_.begin(); it != timers_.end(); ++it) {
                    if (*it == h) {
                        esp_timer_delete(h);
                        timers_.erase(it);
                        break;
                    }
                }
            });
        };
        args.arg = msg;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "user_timer";

        esp_timer_handle_t h;
        if (esp_timer_create(&args, &h) != ESP_OK) {
            delete msg;
            return std::string("No se pudo crear el temporizador");
        }
        msg->handle = h;
        {
            std::lock_guard<std::mutex> g(mutex_);
            timers_.push_back(h);
        }
        esp_timer_start_once(h, static_cast<uint64_t>(seconds) * 1000000ULL);
        ESP_LOGI(DRAW_TIMER_TAG, "Temporizador de %d s", seconds);
        return std::string("Temporizador de ") + std::to_string(seconds) + " segundos activado";
    }

    static void CancelAllTimers() {
        std::lock_guard<std::mutex> g(mutex_);
        for (auto h : timers_) {
            esp_timer_stop(h);
            esp_timer_delete(h);
        }
        timers_.clear();
    }
};
