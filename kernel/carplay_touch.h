// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>

namespace idroid::carplay {

static constexpr size_t kMaxTouchSlots = 5;

struct TouchField {
  uint16_t bit_offset = 0;
  uint8_t bit_size = 0;
  int32_t logical_min = 0;
  int32_t logical_max = 0;
  bool present = false;
};

struct TouchSlotLayout {
  TouchField slot{};      // optional 0x0D/0x38 (Transducer Index) or 0x0D/0x51 (Contact ID)
  TouchField tip{};       // required 0x0D/0x42 (Tip Switch), 0x0D/0x33 (Touch), or 0x09/0x01 (Button 1)
  TouchField in_range{};  // optional 0x0D/0x32 (In Range)
  TouchField x{};         // required 0x01/0x30 (X)
  TouchField y{};         // required 0x01/0x31 (Y)
};

struct TouchLayout {
  uint16_t width = 0, height = 0;
  bool uses_report_ids = false;
  uint8_t report_id = 0;
  uint16_t report_bytes = 0;
  uint8_t slot_count = 0;
  bool serial_contacts = false;
  bool strict_xcertplay = false;
  TouchField contact_count{};
  TouchSlotLayout slots[kMaxTouchSlots]{};
};

struct Contact {
  bool down;
  float x, y;
};

inline bool accepts_display(std::string_view executable, std::string_view transport,
                            bool car_device, std::string_view uuid) {
  if (executable != "/usr/libexec/airplayd" || transport != "AirPlay" || !car_device || uuid.size() != 36)
    return false;
  bool nonzero = false;
  for (size_t i = 0; i < uuid.size(); ++i) {
    char ch = uuid[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (ch != '-') return false;
      continue;
    }
    if (!(ch >= '0' && ch <= '9') && !(ch >= 'A' && ch <= 'F') && !(ch >= 'a' && ch <= 'f'))
      return false;
    nonzero |= ch != '0';
  }
  return nonzero;
}

inline bool accepts_button_device(std::string_view executable, std::string_view transport,
                                  bool car_device) {
  return executable == "/usr/libexec/airplayd" && transport == "AirPlay" && car_device;
}

// Protected by the shared user-device lock. Connection state is separate
// from buffered input so neither an unplug nor the final lift can be lost.
struct TouchFrame {
  Contact finger[kMaxTouchSlots];
  uint64_t time_ns;  // monotonic time of receipt, before a possible queue stall
  uint8_t valid_mask = 0;  // 0 = full parallel snapshot; nonzero = bitmask of updated contacts
  uint8_t serial = 0;      // nonzero = serial multi-touch (preserve unspecified contacts)
};

struct TouchQueue {
  static constexpr unsigned capacity = 64;
  TouchFrame frames[capacity];
  unsigned head, count;
  int source, last_source;
  int32_t producer_pid;  // guest PID, retained until the reader has been woken

  // A new connection can replace the old one before its close arrives.
  // Never reuse buffered touches or let a stale close detach the replacement.
  int attach(int32_t pid) {
    producer_pid = pid;
    last_source = last_source == INT32_MAX ? 1 : last_source + 1;
    source = last_source;
    head = count = 0;
    return source;
  }

  // A reaper may recover the shared lock after the producer cleared
  // source but died during wake. Repeat the wake in that case as well.
  bool release_process(int32_t pid, auto wake) {
    if (pid <= 0 || pid != producer_pid) return false;
    source = 0;
    head = count = 0;
    wake();
    producer_pid = 0;
    return true;
  }

  bool detach(int owner, auto wake) {
    return owner && owner == source && release_process(producer_pid, wake);
  }

  bool push(int owner, const TouchFrame& frame) {
    if (!owner || owner != source) return false;
    // Both contacts are absolute. If the reader stalls, retain the leading
    // edges and replace the final snapshot with the most recent one.
    if (count < capacity) ++count;
    frames[(head + count - 1) % capacity] = frame;
    return true;
  }

  bool pop(TouchFrame& frame) {
    if (!count) return false;
    frame = frames[head];
    head = (head + 1) % capacity;
    --count;
    return true;
  }
};

inline uint16_t read_le16(const char* p) {
  return static_cast<uint8_t>(p[0]) | (static_cast<uint8_t>(p[1]) << 8);
}

inline int32_t sign_extend_hid(uint32_t uval, size_t len) {
  if (len == 1u) return static_cast<int32_t>(static_cast<int8_t>(uval & 0xffu));
  if (len == 2u) return static_cast<int32_t>(static_cast<int16_t>(uval & 0xffffu));
  if (len == 4u) return static_cast<int32_t>(uval);
  return 0;
}

inline uint32_t read_ubits(const uint8_t* data, size_t data_len, uint16_t bit_offset, uint8_t bit_size) {
  if (bit_size == 0u || bit_size > 32u) return 0;
  uint32_t out = 0;
  for (uint8_t b = 0; b < bit_size; ++b) {
    size_t pos = static_cast<size_t>(bit_offset) + b;
    size_t byte_idx = pos / 8u;
    if (byte_idx >= data_len) return out;
    uint32_t bit = (data[byte_idx] >> (pos % 8u)) & 1u;
    out |= bit << b;
  }
  return out;
}

inline int32_t read_sbits(const uint8_t* data, size_t data_len, uint16_t bit_offset, uint8_t bit_size) {
  if (bit_size == 0u || bit_size > 32u) return 0;
  uint32_t u = read_ubits(data, data_len, bit_offset, bit_size);
  if (bit_size < 32u && (u & (1u << (bit_size - 1u)))) {
    u |= (~0u << bit_size);
  }
  return static_cast<int32_t>(u);
}

inline bool parse_xcertplay_descriptor(std::string_view descriptor, TouchLayout* out) {
  if (!out || descriptor.size() != 109) return false;
  auto take = [&](std::initializer_list<uint8_t> items) {
    for (uint8_t item : items) {
      if (descriptor.empty() || static_cast<uint8_t>(descriptor.front()) != item) return false;
      descriptor.remove_prefix(1);
    }
    return true;
  };
  auto maximum = [&](uint16_t& value) {
    if (!take({0x26}) || descriptor.size() < 2) return false;
    value = read_le16(descriptor.data());
    descriptor.remove_prefix(2);
    return value != 0;
  };
  if (!take({0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01})) return false;
  TouchLayout layout{};
  for (int i = 0; i < 2; ++i) {
    uint16_t w = 0, h = 0;
    if (!take({0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02}) ||
        !take({0x09, 0x38, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02}) ||
        !take({0x15, 0x00, 0x25, 0x01, 0x09, 0x33, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02}) ||
        !take({0x95, 0x07, 0x81, 0x03}) ||
        !take({0x05, 0x01}) || !maximum(w) ||
        !take({0x09, 0x30, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02}) ||
        !maximum(h) || !take({0x09, 0x31, 0x81, 0x02, 0xc0})) return false;
    if (i && (w != layout.width || h != layout.height)) return false;
    layout.width = w;
    layout.height = h;
    uint16_t base = static_cast<uint16_t>(i * 48);
    layout.slots[i].slot = {base, 8, 0, 255, true};
    layout.slots[i].tip = {static_cast<uint16_t>(base + 8), 1, 0, 1, true};
    layout.slots[i].x = {static_cast<uint16_t>(base + 16), 16, 0, w, true};
    layout.slots[i].y = {static_cast<uint16_t>(base + 32), 16, 0, h, true};
  }
  if (!take({0xc0}) || !descriptor.empty()) return false;
  layout.uses_report_ids = false;
  layout.report_id = 0;
  layout.report_bytes = 12;
  layout.slot_count = 2;
  layout.strict_xcertplay = true;
  *out = layout;
  return true;
}

// General USB HID 1.11 Touch Screen descriptor parser supporting both OEM
// factory CarPlay head units (single-touch, parallel multi-touch, and serial
// contact-ID multi-touch with or without Report IDs) and xcertplay's 109-byte
// two-finger layout.
inline bool parse_descriptor(std::string_view descriptor, TouchLayout* out) {
  if (!out || descriptor.empty() || descriptor.size() > 1024) return false;
  if (parse_xcertplay_descriptor(descriptor, out)) return true;

  struct Global {
    uint16_t usage_page = 0;
    int32_t logical_min = 0;
    int32_t logical_max = 0;
    bool has_lmin = false;
    bool has_lmax = false;
    uint32_t report_size = 0;
    uint32_t report_count = 0;
    uint8_t report_id = 0;
  };
  struct ReportBits {
    uint8_t id = 0;
    uint16_t bits = 0;
  };
  Global stack[4]{};
  int sp = 0;
  Global g{};
  uint32_t local_usages[64]{};
  size_t local_usage_count = 0;
  bool has_min = false, has_max = false;
  uint32_t usage_min = 0, usage_max = 0;

  int depth = 0;
  int touchscreen_depth = 0;
  int finger_depth = 0;
  bool saw_touchscreen = false;
  bool dangling_after_close = false;
  bool saw_any_report_id = false;
  bool saw_unnumbered_input = false;
  bool have_touch_report_id = false;
  uint8_t touch_report_id = 0;
  ReportBits reports[16]{};
  size_t report_count = 0;

  TouchLayout layout{};
  int cur_slot = -1;
  bool implicit_single_slot = false;

  auto find_or_add_report = [&](uint8_t id) -> ReportBits* {
    for (size_t i = 0; i < report_count; ++i) {
      if (reports[i].id == id) return &reports[i];
    }
    if (report_count >= 16u) return nullptr;
    reports[report_count] = {id, 0};
    return &reports[report_count++];
  };

  size_t pos = 0;
  while (pos < descriptor.size()) {
    uint8_t prefix = static_cast<uint8_t>(descriptor[pos++]);
    if (prefix == 0xfe) return false;  // reject long items
    uint8_t size_code = prefix & 0x03u;
    size_t len = (size_code == 3u) ? 4u : size_code;
    if (pos + len > descriptor.size()) return false;
    uint32_t uval = 0;
    for (size_t i = 0; i < len; ++i) {
      uval |= static_cast<uint32_t>(static_cast<uint8_t>(descriptor[pos + i])) << (8u * i);
    }
    pos += len;

    uint8_t type = (prefix >> 2) & 0x03u;
    uint8_t tag = (prefix >> 4) & 0x0fu;

    if (type == 1u) {  // Global
      if (depth == 0 && saw_touchscreen) dangling_after_close = true;
      if (tag > 0xbu) return false;
      switch (tag) {
        case 0x0u:
          if (uval > 0xffffu) return false;
          g.usage_page = static_cast<uint16_t>(uval);
          break;
        case 0x1u:  // Logical Minimum
          g.logical_min = sign_extend_hid(uval, len);
          g.has_lmin = true;
          break;
        case 0x2u: {  // Logical Maximum (handle unsigned OEM encodings when min >= 0)
          int32_t sv = sign_extend_hid(uval, len);
          if (g.has_lmin && g.logical_min >= 0 && sv < g.logical_min && uval <= 0x7fffffffu) {
            sv = static_cast<int32_t>(uval);
          }
          g.logical_max = sv;
          g.has_lmax = true;
          break;
        }
        case 0x7u:  // Report Size
          if (uval > 64u) return false;
          g.report_size = uval;
          break;
        case 0x8u:  // Report ID
          if (uval == 0u || uval > 255u) return false;
          g.report_id = static_cast<uint8_t>(uval);
          saw_any_report_id = true;
          break;
        case 0x9u:  // Report Count
          if (uval > 128u) return false;
          g.report_count = uval;
          break;
        case 0xau:  // Push
          if (len != 0u || sp >= 4) return false;
          stack[sp++] = g;
          break;
        case 0xbu:  // Pop
          if (len != 0u || sp <= 0) return false;
          g = stack[--sp];
          break;
        default:
          break;
      }
    } else if (type == 2u) {  // Local
      if (depth == 0 && saw_touchscreen) dangling_after_close = true;
      if (tag > 0xau) return false;
      switch (tag) {
        case 0x0u: {
          uint32_t full = (len == 4u) ? uval : ((static_cast<uint32_t>(g.usage_page) << 16) | (uval & 0xffffu));
          if (local_usage_count < std::size(local_usages)) local_usages[local_usage_count++] = full;
          break;
        }
        case 0x1u:
          usage_min = (len == 4u) ? uval : ((static_cast<uint32_t>(g.usage_page) << 16) | (uval & 0xffffu));
          has_min = true;
          break;
        case 0x2u:
          usage_max = (len == 4u) ? uval : ((static_cast<uint32_t>(g.usage_page) << 16) | (uval & 0xffffu));
          has_max = true;
          break;
        default:
          break;
      }
    } else if (type == 0u) {  // Main
      if (tag == 0xau) {  // Collection
        dangling_after_close = false;
        if (++depth > 8) return false;
        uint32_t col_usage = local_usage_count > 0 ? local_usages[local_usage_count - 1] : 0;
        uint16_t col_page = static_cast<uint16_t>(col_usage >> 16);
        uint16_t col_id = static_cast<uint16_t>(col_usage & 0xffffu);
        if (depth == 1 && uval == 0x01u && col_page == 0x0du && col_id == 0x04u) {
          touchscreen_depth = depth;
          saw_touchscreen = true;
        } else if (touchscreen_depth > 0 && finger_depth == 0 &&
                   (uval == 0x00u || uval == 0x02u) && col_page == 0x0du && col_id == 0x22u) {
          if (implicit_single_slot) return false;
          finger_depth = depth;
          if (layout.slot_count < kMaxTouchSlots) {
            cur_slot = static_cast<int>(layout.slot_count++);
            layout.slots[cur_slot] = {};
          } else {
            cur_slot = -1;
          }
        } else if (touchscreen_depth > 0 && depth > touchscreen_depth) {
          // Reject unknown nested collections inside Touch Screen when they have a malformed usage/type.
          if (col_page != 0x0du && col_page != 0x01u) return false;
          if (col_page == 0x0du && col_id == 0x22u && uval != 0x00u && uval != 0x02u) return false;
        }
      } else if (tag == 0xcu) {  // End Collection
        if (depth == finger_depth) {
          finger_depth = 0;
          cur_slot = -1;
        }
        if (depth == touchscreen_depth) touchscreen_depth = 0;
        if (--depth < 0) return false;
      } else if (tag == 0x8u) {  // Input
        if (depth <= 0 || g.report_size == 0u || g.report_count == 0u) return false;
        if (g.report_id == 0u) saw_unnumbered_input = true;
        if (saw_any_report_id && saw_unnumbered_input) return false;
        ReportBits* rep = find_or_add_report(g.report_id);
        if (!rep) return false;
        uint32_t span = g.report_size * g.report_count;
        if (rep->bits + span > 2048u) return false;

        bool is_const = (uval & 0x01u) != 0u;
        bool is_var = (uval & 0x02u) != 0u;

        if (touchscreen_depth > 0 && !is_const && is_var) {
          if (local_usage_count == 0 && !(has_min && has_max)) return false;
          for (uint32_t i = 0; i < g.report_count; ++i) {
            uint32_t full = 0;
            if (local_usage_count > 0) {
              full = local_usages[i < local_usage_count ? i : (local_usage_count - 1)];
            } else if (has_min && has_max && usage_max >= usage_min) {
              full = (usage_min + i <= usage_max) ? (usage_min + i) : usage_max;
            }
            uint16_t page = static_cast<uint16_t>(full >> 16);
            uint16_t usage = static_cast<uint16_t>(full & 0xffffu);
            uint16_t boff = static_cast<uint16_t>(rep->bits + i * g.report_size);
            int32_t lmin = g.has_lmin ? g.logical_min : 0;
            int32_t lmax = g.has_lmax ? g.logical_max : ((g.report_size < 32u) ? static_cast<int32_t>((1u << g.report_size) - 1u) : 0x7fffffff);

            bool is_contact_usage =
                (page == 0x0du && (usage == 0x42u || usage == 0x33u || usage == 0x32u || usage == 0x38u || usage == 0x51u)) ||
                (page == 0x01u && (usage == 0x30u || usage == 0x31u)) ||
                (page == 0x09u && usage == 0x01u);

            if (is_contact_usage && finger_depth == 0 && depth > touchscreen_depth) {
              return false;
            }
            if (is_contact_usage && finger_depth == 0 && depth == touchscreen_depth && cur_slot < 0) {
              // Single-touch descriptor with fields directly under Touch Screen.
              if (layout.slot_count == 0) {
                cur_slot = static_cast<int>(layout.slot_count++);
                layout.slots[cur_slot] = {};
                implicit_single_slot = true;
              } else if (implicit_single_slot) {
                cur_slot = 0;
              }
            }

            if (page == 0x0du && usage == 0x54u) {  // Contact Count
              if (g.report_size <= 16u) {
                layout.contact_count = {boff, static_cast<uint8_t>(g.report_size), lmin, lmax, true};
              }
            } else if (cur_slot >= 0) {
              TouchSlotLayout& sl = layout.slots[cur_slot];
              TouchField f{boff, static_cast<uint8_t>(g.report_size), lmin, lmax, true};
              if (page == 0x0du && (usage == 0x38u || usage == 0x51u)) {
                if (g.report_size <= 16u && !sl.slot.present) sl.slot = f;
              } else if ((page == 0x0du && (usage == 0x42u || usage == 0x33u)) ||
                         (page == 0x09u && usage == 0x01u)) {
                if (g.report_size <= 8u && lmax > lmin && !sl.tip.present) sl.tip = f;
              } else if (page == 0x0du && usage == 0x32u) {
                if (g.report_size <= 8u && !sl.in_range.present) sl.in_range = f;
              } else if (page == 0x01u && usage == 0x30u) {
                if (g.report_size >= 1u && g.report_size <= 32u && lmax > lmin && !sl.x.present) {
                  sl.x = f;
                  if (!have_touch_report_id) {
                    touch_report_id = g.report_id;
                    have_touch_report_id = true;
                  } else if (touch_report_id != g.report_id) {
                    return false;
                  }
                }
              } else if (page == 0x01u && usage == 0x31u) {
                if (g.report_size >= 1u && g.report_size <= 32u && lmax > lmin && !sl.y.present) {
                  sl.y = f;
                }
              }
            }
          }
        }
        rep->bits = static_cast<uint16_t>(rep->bits + span);
      } else if (tag != 0x9u && tag != 0xbu) {
        return false;
      }
      // Every Main item clears Local state per USB HID 1.11 section 6.2.2.8.
      local_usage_count = 0;
      has_min = has_max = false;
      usage_min = usage_max = 0;
    } else {
      return false;
    }
  }

  if (depth != 0 || sp != 0 || !saw_touchscreen || !have_touch_report_id || dangling_after_close) return false;

  // Every declared Finger slot must be complete (tip + X + Y) with matching coordinate spans.
  if (layout.slot_count == 0) return false;
  int32_t span_x = 0, span_y = 0;
  bool first_has_slot = false;
  for (uint8_t i = 0; i < layout.slot_count; ++i) {
    const TouchSlotLayout& sl = layout.slots[i];
    if (!sl.tip.present || !sl.x.present || !sl.y.present) return false;
    int32_t sx = sl.x.logical_max - sl.x.logical_min;
    int32_t sy = sl.y.logical_max - sl.y.logical_min;
    if (sx <= 0 || sy <= 0) return false;
    if (i == 0) {
      span_x = sx;
      span_y = sy;
      first_has_slot = sl.slot.present;
    } else if (sx != span_x || sy != span_y || sl.slot.present != first_has_slot) {
      return false;
    }
  }

  // Verify report size for the touch report ID is byte-aligned and non-empty.
  uint16_t touch_bits = 0;
  for (size_t i = 0; i < report_count; ++i) {
    if (reports[i].id == touch_report_id) {
      touch_bits = reports[i].bits;
      break;
    }
  }
  if (touch_bits == 0 || (touch_bits % 8u) != 0u) return false;

  layout.uses_report_ids = saw_any_report_id;
  layout.report_id = touch_report_id;
  layout.report_bytes = static_cast<uint16_t>(touch_bits / 8u + (saw_any_report_id ? 1u : 0u));
  layout.width = static_cast<uint16_t>(span_x > 65535 ? 65535 : span_x);
  layout.height = static_cast<uint16_t>(span_y > 65535 ? 65535 : span_y);
  layout.serial_contacts = (layout.slot_count == 1 && layout.slots[0].slot.present && layout.contact_count.present);
  *out = layout;
  return true;
}

inline bool decode_report_contacts(const TouchLayout& layout, std::string_view report,
                                   Contact (&contacts)[kMaxTouchSlots], uint8_t& valid_mask,
                                   bool& serial_mode) {
  valid_mask = 0;
  serial_mode = layout.serial_contacts;
  if (!layout.width || !layout.height || layout.slot_count == 0 || report.size() != layout.report_bytes)
    return false;
  const uint8_t* payload = reinterpret_cast<const uint8_t*>(report.data());
  size_t payload_len = report.size();
  if (layout.uses_report_ids) {
    if (payload_len < 1u || payload[0] != layout.report_id) return false;
    ++payload;
    --payload_len;
  }

  Contact next[kMaxTouchSlots]{};
  if (layout.strict_xcertplay) {
    if (payload_len != 12u) return false;
    for (int i = 0; i < 2; ++i) {
      const char* p = reinterpret_cast<const char*>(payload) + 6 * i;
      if (p[0] != i || static_cast<uint8_t>(p[1]) > 1) return false;
      uint16_t x = read_le16(p + 2), y = read_le16(p + 4);
      if (x > layout.width || y > layout.height) return false;
      next[i] = {p[1] != 0, static_cast<float>(x) / layout.width, static_cast<float>(y) / layout.height};
    }
    contacts[0] = next[0];
    contacts[1] = next[1];
    valid_mask = 0x03u;
    serial_mode = false;
    return true;
  }

  uint8_t mask = 0;
  for (uint8_t i = 0; i < layout.slot_count; ++i) {
    const TouchSlotLayout& sl = layout.slots[i];
    uint32_t raw_tip = read_ubits(payload, payload_len, sl.tip.bit_offset, sl.tip.bit_size);
    bool down = (raw_tip != 0u);
    if (sl.in_range.present) {
      uint32_t raw_range = read_ubits(payload, payload_len, sl.in_range.bit_offset, sl.in_range.bit_size);
      if (raw_range == 0u) down = false;
    }
    int32_t raw_x = (sl.x.logical_min < 0)
                        ? read_sbits(payload, payload_len, sl.x.bit_offset, sl.x.bit_size)
                        : static_cast<int32_t>(read_ubits(payload, payload_len, sl.x.bit_offset, sl.x.bit_size));
    int32_t raw_y = (sl.y.logical_min < 0)
                        ? read_sbits(payload, payload_len, sl.y.bit_offset, sl.y.bit_size)
                        : static_cast<int32_t>(read_ubits(payload, payload_len, sl.y.bit_offset, sl.y.bit_size));

    if (raw_x < sl.x.logical_min) raw_x = sl.x.logical_min;
    if (raw_x > sl.x.logical_max) raw_x = sl.x.logical_max;
    if (raw_y < sl.y.logical_min) raw_y = sl.y.logical_min;
    if (raw_y > sl.y.logical_max) raw_y = sl.y.logical_max;

    float fx = static_cast<float>(raw_x - sl.x.logical_min) /
               static_cast<float>(sl.x.logical_max - sl.x.logical_min);
    float fy = static_cast<float>(raw_y - sl.y.logical_min) /
               static_cast<float>(sl.y.logical_max - sl.y.logical_min);

    uint8_t target = i;
    if (sl.slot.present) {
      uint32_t id = read_ubits(payload, payload_len, sl.slot.bit_offset, sl.slot.bit_size);
      target = static_cast<uint8_t>(id < kMaxTouchSlots ? id : (id % kMaxTouchSlots));
    }
    next[target] = {down, fx, fy};
    mask |= static_cast<uint8_t>(1u << target);
  }

  // Serial multi-touch: if Contact Count == 0, lift every finger.
  if (serial_mode && layout.contact_count.present) {
    uint32_t cc = read_ubits(payload, payload_len, layout.contact_count.bit_offset, layout.contact_count.bit_size);
    if (cc == 0u) {
      serial_mode = false;
      for (size_t i = 0; i < kMaxTouchSlots; ++i) next[i].down = false;
      mask = (1u << kMaxTouchSlots) - 1u;
    }
  }

  for (size_t i = 0; i < kMaxTouchSlots; ++i) {
    if (mask & (1u << i)) contacts[i] = next[i];
    else if (!serial_mode) contacts[i] = {};
  }
  valid_mask = mask;
  return true;
}

// Compatibility overload for two-finger tests.
inline bool decode_report(const TouchLayout& layout, std::string_view report, Contact (&contacts)[2]) {
  Contact full[kMaxTouchSlots]{};
  uint8_t mask = 0;
  bool serial = false;
  if (!decode_report_contacts(layout, report, full, mask, serial)) return false;
  contacts[0] = full[0];
  contacts[1] = full[1];
  return true;
}

// CarPlay steering wheel, console button, telephony, D-Pad, and rotary knob
// HID support (USB HID 1.11 short-item parser).
struct ButtonField {
  uint8_t report_id = 0;
  uint16_t bit_offset = 0;
  uint8_t bit_size = 1;
  uint16_t page = 0;
  uint16_t usage = 0;
  bool is_relative = false;
  bool is_hat = false;
  bool is_axis = false;
  bool is_array = false;
  int32_t logical_min = 0;
  int32_t logical_max = 1;
};

struct ButtonReportSize {
  uint8_t report_id = 0;
  uint16_t total_bits = 0;
};

struct ButtonLayout {
  static constexpr size_t kMaxFields = 64;
  static constexpr size_t kMaxReports = 16;
  bool uses_report_ids = false;
  uint8_t field_count = 0;
  uint8_t report_count = 0;
  ButtonField fields[kMaxFields]{};
  ButtonReportSize reports[kMaxReports]{};

  size_t expected_bytes(uint8_t report_id) const {
    for (uint8_t i = 0; i < report_count; ++i) {
      if (reports[i].report_id == report_id) {
        return (static_cast<size_t>(reports[i].total_bits) + 7u) / 8u + (uses_report_ids ? 1u : 0u);
      }
    }
    return 0;
  }
};

struct ButtonState {
  static constexpr size_t kMaxArrayUsages = 8;
  uint64_t pressed_mask = 0;
  uint8_t hat_dir_mask = 0;   // bit 0: Up, 1: Down, 2: Right, 3: Left
  uint8_t axis_dir_mask = 0;  // bit 0: Up (-Y), 1: Down (+Y), 2: Right (+X), 3: Left (-X)
  uint8_t array_count = 0;
  uint16_t array_usages[kMaxArrayUsages]{};
};

struct KeyEdge {
  uint16_t page = 0;
  uint16_t usage = 0;
  bool down = false;
};

struct ScrollDelta {
  int32_t x = 0;
  int32_t y = 0;
  int32_t z = 0;
};

inline bool is_supported_button_usage(uint16_t page, uint16_t usage) {
  if (page == 0x0cu) return usage >= 1u && usage <= 0x2ffu;
  if (page == 0x0bu) return usage >= 1u && usage <= 0xffu;
  if (page == 0x01u) {
    return usage == 0x30u || usage == 0x31u ||
           usage == 0x37u || usage == 0x38u || usage == 0x39u ||
           (usage >= 0x80u && usage <= 0x9fu);
  }
  if (page == 0x07u) return usage >= 4u && usage <= 0xe7u;
  if (page == 0x09u) return usage >= 1u && usage <= 0x10u;
  return false;
}

inline bool parse_button_descriptor(std::string_view descriptor, ButtonLayout* out) {
  if (!out || descriptor.empty() || descriptor.size() > 1024) return false;
  struct Global {
    uint16_t usage_page = 0;
    int32_t logical_min = 0;
    int32_t logical_max = 1;
    uint32_t report_size = 0;
    uint32_t report_count = 0;
    uint8_t report_id = 0;
  };
  Global stack[4]{};
  int sp = 0;
  Global g{};
  uint32_t local_usages[64]{};
  size_t local_usage_count = 0;
  bool has_min = false, has_max = false;
  uint32_t usage_min = 0, usage_max = 0;
  int collection_depth = 0;
  bool saw_any_report_id = false;
  bool saw_unnumbered_input = false;
  ButtonLayout layout{};

  auto find_or_add_report = [&](uint8_t id) -> ButtonReportSize* {
    for (uint8_t i = 0; i < layout.report_count; ++i) {
      if (layout.reports[i].report_id == id) return &layout.reports[i];
    }
    if (layout.report_count >= ButtonLayout::kMaxReports) return nullptr;
    ButtonReportSize* r = &layout.reports[layout.report_count++];
    r->report_id = id;
    r->total_bits = 0;
    return r;
  };

  size_t pos = 0;
  while (pos < descriptor.size()) {
    uint8_t prefix = static_cast<uint8_t>(descriptor[pos++]);
    if (prefix == 0xfe) return false;  // reject long items
    uint8_t size_code = prefix & 0x03u;
    size_t len = (size_code == 3u) ? 4u : size_code;
    if (pos + len > descriptor.size()) return false;
    uint32_t uval = 0;
    for (size_t i = 0; i < len; ++i) {
      uval |= static_cast<uint32_t>(static_cast<uint8_t>(descriptor[pos + i])) << (8u * i);
    }
    pos += len;

    uint8_t type = (prefix >> 2) & 0x03u;
    uint8_t tag = (prefix >> 4) & 0x0fu;

    if (type == 1u) {  // Global
      if (tag > 0xbu) return false;
      switch (tag) {
        case 0x0u:  // Usage Page
          if (uval > 0xffffu) return false;
          g.usage_page = static_cast<uint16_t>(uval);
          break;
        case 0x1u:  // Logical Minimum
          g.logical_min = sign_extend_hid(uval, len);
          break;
        case 0x2u:  // Logical Maximum
          g.logical_max = sign_extend_hid(uval, len);
          break;
        case 0x7u:  // Report Size
          if (uval > 64u) return false;
          g.report_size = uval;
          break;
        case 0x8u:  // Report ID
          if (uval == 0u || uval > 255u) return false;
          g.report_id = static_cast<uint8_t>(uval);
          saw_any_report_id = true;
          break;
        case 0x9u:  // Report Count
          if (uval > 128u) return false;
          g.report_count = uval;
          break;
        case 0xau:  // Push
          if (len != 0u || sp >= 4) return false;
          stack[sp++] = g;
          break;
        case 0xbu:  // Pop
          if (len != 0u || sp <= 0) return false;
          g = stack[--sp];
          break;
        default:
          break;
      }
    } else if (type == 2u) {  // Local
      if (tag > 0xau) return false;
      switch (tag) {
        case 0x0u: {  // Usage
          uint32_t full = (len == 4u) ? uval : ((static_cast<uint32_t>(g.usage_page) << 16) | (uval & 0xffffu));
          if (local_usage_count < std::size(local_usages)) local_usages[local_usage_count++] = full;
          break;
        }
        case 0x1u:  // Usage Minimum
          usage_min = (len == 4u) ? uval : ((static_cast<uint32_t>(g.usage_page) << 16) | (uval & 0xffffu));
          has_min = true;
          break;
        case 0x2u:  // Usage Maximum
          usage_max = (len == 4u) ? uval : ((static_cast<uint32_t>(g.usage_page) << 16) | (uval & 0xffffu));
          has_max = true;
          break;
        default:
          break;
      }
    } else if (type == 0u) {  // Main
      if (tag == 0xau) {  // Collection
        if (++collection_depth > 8) return false;
        if (collection_depth == 1) {
          uint32_t col_usage = local_usage_count > 0 ? local_usages[local_usage_count - 1] : 0;
          uint16_t col_page = static_cast<uint16_t>(col_usage >> 16);
          if (col_page == 0x0du) return false;  // Digitizer / Touch Screen is never a button/knob device
        }
      } else if (tag == 0xcu) {  // End Collection
        if (--collection_depth < 0) return false;
      } else if (tag == 0x8u) {  // Input
        if (collection_depth <= 0 || g.report_size == 0u || g.report_count == 0u) return false;
        if (g.report_id == 0u) saw_unnumbered_input = true;
        if (saw_any_report_id && saw_unnumbered_input) return false;
        ButtonReportSize* rep = find_or_add_report(g.report_id);
        if (!rep) return false;
        uint32_t span = g.report_size * g.report_count;
        if (rep->total_bits + span > 1024u) return false;

        bool is_const = (uval & 0x01u) != 0u;
        bool is_var = (uval & 0x02u) != 0u;
        bool is_rel = (uval & 0x04u) != 0u;

        if (!is_const && is_var) {
          for (uint32_t i = 0; i < g.report_count; ++i) {
            uint32_t full_usage = 0;
            if (local_usage_count > 0) {
              full_usage = local_usages[i < local_usage_count ? i : (local_usage_count - 1)];
            } else if (has_min && has_max && usage_max >= usage_min) {
              full_usage = (usage_min + i <= usage_max) ? (usage_min + i) : usage_max;
            }
            uint16_t page = static_cast<uint16_t>(full_usage >> 16);
            uint16_t usage = static_cast<uint16_t>(full_usage & 0xffffu);
            if (!is_supported_button_usage(page, usage)) continue;

            bool is_desktop_control = (page == 0x01u &&
                (usage == 0x30u || usage == 0x31u || usage == 0x37u || usage == 0x38u || usage == 0x39u));
            bool accept_button = (!is_rel && g.report_size >= 1u && g.report_size <= 8u && !is_desktop_control);
            bool accept_dial = (is_rel &&
                                (g.report_size == 4u || g.report_size == 8u || g.report_size == 16u || g.report_size == 32u) &&
                                page == 0x01u && (usage == 0x37u || usage == 0x38u));
            bool accept_hat = (!is_rel && g.report_size >= 3u && g.report_size <= 8u &&
                               page == 0x01u && usage == 0x39u);
            bool accept_axis = (!is_rel && g.report_size >= 2u && g.report_size <= 16u &&
                                g.logical_min < g.logical_max &&
                                ((g.logical_min < 0 && g.logical_max > 0) ||
                                 (g.logical_max - g.logical_min) <= 255) &&
                                page == 0x01u && (usage == 0x30u || usage == 0x31u));
            if ((accept_button || accept_dial || accept_hat || accept_axis) &&
                layout.field_count < ButtonLayout::kMaxFields) {
              ButtonField& f = layout.fields[layout.field_count++];
              f.report_id = g.report_id;
              f.bit_offset = static_cast<uint16_t>(rep->total_bits + i * g.report_size);
              f.bit_size = static_cast<uint8_t>(g.report_size);
              f.page = page;
              f.usage = usage;
              f.is_relative = accept_dial;
              f.is_hat = accept_hat;
              f.is_axis = accept_axis;
              f.is_array = false;
              f.logical_min = g.logical_min;
              f.logical_max = g.logical_max;
            }
          }
        } else if (!is_const && !is_var && !is_rel && g.usage_page == 0x0cu &&
                   (g.report_size == 8u || g.report_size == 16u) &&
                   g.report_count <= ButtonState::kMaxArrayUsages) {
          // Consumer Control Array Input (used by some OEM steering-wheel/console HID descriptors).
          for (uint32_t i = 0; i < g.report_count && layout.field_count < ButtonLayout::kMaxFields; ++i) {
            ButtonField& f = layout.fields[layout.field_count++];
            f.report_id = g.report_id;
            f.bit_offset = static_cast<uint16_t>(rep->total_bits + i * g.report_size);
            f.bit_size = static_cast<uint8_t>(g.report_size);
            f.page = 0x0cu;
            f.usage = 0;
            f.is_relative = false;
            f.is_hat = false;
            f.is_axis = false;
            f.is_array = true;
            f.logical_min = g.logical_min;
            f.logical_max = g.logical_max;
          }
        }
        rep->total_bits = static_cast<uint16_t>(rep->total_bits + span);
      }
      // Every Main item clears Local item state per USB HID 1.11 section 6.2.2.8.
      local_usage_count = 0;
      has_min = has_max = false;
      usage_min = usage_max = 0;
    } else {
      return false;
    }
  }

  if (collection_depth != 0 || sp != 0 || layout.field_count == 0) return false;
  layout.uses_report_ids = saw_any_report_id;
  *out = layout;
  return true;
}

inline bool decode_button_report_ex(const ButtonLayout& layout, ButtonState& state,
                                    std::string_view report, KeyEdge (&out)[32], size_t& out_count,
                                    ScrollDelta* scroll) {
  out_count = 0;
  if (scroll) *scroll = {};
  if (layout.field_count == 0 || report.empty()) return false;
  uint8_t rid = 0;
  const uint8_t* payload = reinterpret_cast<const uint8_t*>(report.data());
  size_t payload_len = report.size();
  if (layout.uses_report_ids) {
    rid = payload[0];
    ++payload;
    --payload_len;
  }
  size_t expect = layout.expected_bytes(rid);
  if (expect == 0 || report.size() != expect) return false;

  static constexpr uint16_t kDpadUsages[4] = {0x90u, 0x91u, 0x92u, 0x93u};
  uint64_t next_mask = state.pressed_mask;
  bool saw_axis = false;
  uint8_t next_axis_mask = state.axis_dir_mask;
  bool saw_array = false;
  uint16_t next_array[ButtonState::kMaxArrayUsages]{};
  uint8_t next_array_count = 0;

  for (uint8_t i = 0; i < layout.field_count; ++i) {
    const ButtonField& f = layout.fields[i];
    if (f.report_id != rid) continue;
    if (f.is_relative) {
      int32_t delta = read_sbits(payload, payload_len, f.bit_offset, f.bit_size);
      if (delta == 0) continue;
      if (scroll) {
        if (f.usage == 0x38u) scroll->y += delta;
        else scroll->z += delta;
      } else {
        int steps = delta < 0 ? -delta : delta;
        if (steps > 8) steps = 8;
        uint16_t nav_usage = (delta > 0) ? 0x8eu /* legacy dial right */ : 0x8fu /* legacy dial left */;
        for (int s = 0; s < steps && out_count + 2u <= 32u; ++s) {
          out[out_count++] = {0x01u, nav_usage, true};
          out[out_count++] = {0x01u, nav_usage, false};
        }
      }
      continue;
    }
    if (f.is_hat) {
      int32_t raw = static_cast<int32_t>(read_ubits(payload, payload_len, f.bit_offset, f.bit_size));
      uint8_t dir = 0;
      int32_t v = raw - f.logical_min;
      if (f.logical_max - f.logical_min == 7 && v >= 0 && v <= 7) {
        if (v == 0 || v == 1 || v == 7) dir |= 1u;  // Up
        if (v == 3 || v == 4 || v == 5) dir |= 2u;  // Down
        if (v == 1 || v == 2 || v == 3) dir |= 4u;  // Right
        if (v == 5 || v == 6 || v == 7) dir |= 8u;  // Left
      } else if (f.logical_max - f.logical_min == 3 && v >= 0 && v <= 3) {
        if (v == 0) dir = 1u;
        else if (v == 1) dir = 4u;
        else if (v == 2) dir = 2u;
        else if (v == 3) dir = 8u;
      }
      for (uint8_t d = 0; d < 4u; ++d) {
        bool was = (state.hat_dir_mask & (1u << d)) != 0u;
        bool now = (dir & (1u << d)) != 0u;
        if (now != was && out_count < 32u) {
          out[out_count++] = {0x01u, kDpadUsages[d], now};
        }
      }
      state.hat_dir_mask = dir;
      continue;
    }
    if (f.is_axis) {
      saw_axis = true;
      int32_t raw = (f.logical_min < 0)
                        ? read_sbits(payload, payload_len, f.bit_offset, f.bit_size)
                        : static_cast<int32_t>(read_ubits(payload, payload_len, f.bit_offset, f.bit_size));
      int32_t span = f.logical_max - f.logical_min;
      int32_t neg_thresh, pos_thresh;
      if (f.logical_min < 0 && f.logical_max > 0) {
        int32_t neg_mag = -f.logical_min;
        int32_t pos_mag = f.logical_max;
        neg_thresh = (neg_mag >= 16) ? -(neg_mag / 8) : -1;
        pos_thresh = (pos_mag >= 16) ? (pos_mag / 8) : 1;
      } else {
        neg_thresh = f.logical_min + span / 4;
        pos_thresh = f.logical_max - span / 4;
      }
      if (f.usage == 0x30u) {  // X: Left (-X, bit 3) / Right (+X, bit 2)
        next_axis_mask &= static_cast<uint8_t>(~(4u | 8u));
        if (raw >= pos_thresh) next_axis_mask |= 4u;
        else if (raw <= neg_thresh) next_axis_mask |= 8u;
      } else if (f.usage == 0x31u) {  // Y: Up (-Y, bit 0) / Down (+Y, bit 1)
        next_axis_mask &= static_cast<uint8_t>(~(1u | 2u));
        if (raw <= neg_thresh) next_axis_mask |= 1u;
        else if (raw >= pos_thresh) next_axis_mask |= 2u;
      }
      continue;
    }
    if (f.is_array) {
      saw_array = true;
      uint32_t raw = read_ubits(payload, payload_len, f.bit_offset, f.bit_size);
      if (raw >= 1u && raw <= 0x2ffu && next_array_count < ButtonState::kMaxArrayUsages) {
        uint16_t u16 = static_cast<uint16_t>(raw);
        bool dup = false;
        for (uint8_t k = 0; k < next_array_count; ++k) {
          if (next_array[k] == u16) { dup = true; break; }
        }
        if (!dup) next_array[next_array_count++] = u16;
      }
      continue;
    }
    if ((static_cast<size_t>(f.bit_offset) + f.bit_size + 7u) / 8u > payload_len) return false;
    bool down = read_ubits(payload, payload_len, f.bit_offset, f.bit_size) != 0u;
    uint64_t bit = 1ull << i;
    bool was_down = (state.pressed_mask & bit) != 0u;
    if (down != was_down) {
      if (down) next_mask |= bit;
      else next_mask &= ~bit;
      if (out_count < 32u) {
        uint16_t emit_page = f.page;
        uint16_t emit_usage = f.usage;
        // Map Generic Button 1 (rotary knob push) to Consumer Menu Pick (Select).
        if (emit_page == 0x09u && emit_usage == 0x01u) {
          emit_page = 0x0cu;
          emit_usage = 0x41u;
        }
        out[out_count++] = {emit_page, emit_usage, down};
      }
    }
  }
  if (saw_axis) {
    for (uint8_t d = 0; d < 4u; ++d) {
      bool was = (state.axis_dir_mask & (1u << d)) != 0u;
      bool now = (next_axis_mask & (1u << d)) != 0u;
      if (now != was && out_count < 32u) {
        out[out_count++] = {0x01u, kDpadUsages[d], now};
      }
    }
    state.axis_dir_mask = next_axis_mask;
  }
  if (saw_array) {
    for (uint8_t old_i = 0; old_i < state.array_count; ++old_i) {
      uint16_t u = state.array_usages[old_i];
      bool still = false;
      for (uint8_t k = 0; k < next_array_count; ++k) {
        if (next_array[k] == u) { still = true; break; }
      }
      if (!still && out_count < 32u) out[out_count++] = {0x0cu, u, false};
    }
    for (uint8_t new_i = 0; new_i < next_array_count; ++new_i) {
      uint16_t u = next_array[new_i];
      bool existed = false;
      for (uint8_t k = 0; k < state.array_count; ++k) {
        if (state.array_usages[k] == u) { existed = true; break; }
      }
      if (!existed && out_count < 32u) out[out_count++] = {0x0cu, u, true};
    }
    state.array_count = next_array_count;
    for (uint8_t k = 0; k < next_array_count; ++k) state.array_usages[k] = next_array[k];
  }
  state.pressed_mask = next_mask;
  return true;
}

inline bool decode_button_report(const ButtonLayout& layout, ButtonState& state,
                                 std::string_view report, KeyEdge (&out)[32], size_t& out_count) {
  return decode_button_report_ex(layout, state, report, out, out_count, nullptr);
}

inline void release_all_buttons(const ButtonLayout& layout, ButtonState& state,
                                KeyEdge (&out)[32], size_t& out_count) {
  out_count = 0;
  uint64_t mask = state.pressed_mask;
  state.pressed_mask = 0;
  for (uint8_t i = 0; i < layout.field_count && mask != 0u; ++i) {
    uint64_t bit = 1ull << i;
    if ((mask & bit) == 0u) continue;
    mask &= ~bit;
    const ButtonField& f = layout.fields[i];
    if (!f.is_relative && !f.is_hat && !f.is_axis && !f.is_array && out_count < 32u) {
      uint16_t emit_page = f.page;
      uint16_t emit_usage = f.usage;
      if (emit_page == 0x09u && emit_usage == 0x01u) {
        emit_page = 0x0cu;
        emit_usage = 0x41u;
      }
      out[out_count++] = {emit_page, emit_usage, false};
    }
  }
  static constexpr uint16_t kHatUsages[4] = {0x90u, 0x91u, 0x92u, 0x93u};
  uint8_t hmask = state.hat_dir_mask | state.axis_dir_mask;
  state.hat_dir_mask = 0;
  state.axis_dir_mask = 0;
  for (uint8_t d = 0; d < 4u; ++d) {
    if ((hmask & (1u << d)) && out_count < 32u) {
      out[out_count++] = {0x01u, kHatUsages[d], false};
    }
  }
  for (uint8_t k = 0; k < state.array_count && out_count < 32u; ++k) {
    out[out_count++] = {0x0cu, state.array_usages[k], false};
  }
  state.array_count = 0;
}

}  // namespace idroid::carplay
