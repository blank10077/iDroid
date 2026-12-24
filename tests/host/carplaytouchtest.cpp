// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstdio>
#include <string>

#include "../../kernel/carplay_touch.h"

using namespace idroid::carplay;

int main() {
  std::string uuid = "12345678-9abC-4000-8000-0123456789ab";
  constexpr auto producer = "/usr/libexec/airplayd";
  assert(accepts_display(producer, "AirPlay", true, uuid));
  assert(!accepts_display("/private/tmp/airplayd", "AirPlay", true, uuid));
  assert(!accepts_display(producer, "USB", true, uuid));
  assert(!accepts_display(producer, "AirPlay", false, uuid));
  assert(!accepts_display(producer, "AirPlay", true, "00000000-0000-0000-0000-000000000000"));
  assert(!accepts_display(producer, "AirPlay", true, uuid + '0'));
  assert(!accepts_display(producer, "AirPlay", true, uuid.substr(1)));
  uuid[8] = 'a';
  assert(!accepts_display(producer, "AirPlay", true, uuid));
  uuid[8] = '-';
  uuid[9] = '\0';
  assert(!accepts_display(producer, "AirPlay", true, uuid));

  // A stalled reader must see the final lift even when the ring wraps.
  TouchQueue queue{};
  TouchFrame frame{};
  assert(!queue.push(0, frame));
  int first = queue.attach(11);
  for (unsigned round = 0; round < 2; ++round) {
    for (unsigned i = 0; i < TouchQueue::capacity + 8; ++i)
      assert(queue.push(first, {{{true, 0.5f, 0.5f}, {true, 0.25f, 0.25f}}, i}));
    assert(queue.push(first, {}));
    for (unsigned i = 0; i + 1 < TouchQueue::capacity; ++i) {
      assert(queue.pop(frame) && frame.finger[0].down && frame.finger[1].down);
      assert(frame.time_ns == i);
    }
    assert(queue.pop(frame) && !frame.finger[0].down && !frame.finger[1].down);
    assert(!queue.pop(frame));
    assert(queue.push(first, {}) && queue.pop(frame));  // shift the next wrap
  }
  assert(queue.push(first, {}));
  int second = queue.attach(12);
  int wakes = 0;
  auto wake = [&] { ++wakes; };
  assert(first != second && !queue.pop(frame));
  assert(!queue.push(first, {}) && !queue.detach(first, wake));
  assert(!queue.release_process(11, wake) && wakes == 0);
  assert(queue.push(second, {}) && queue.pop(frame));
  assert(queue.push(second, {}) && queue.detach(second, wake));
  assert(!queue.release_process(12, wake) && wakes == 1);
  assert(!queue.pop(frame) && !queue.push(second, {}));

  // HID touchscreen descriptor reported by the 1920x1080 TV receiver.
  static constexpr uint8_t bytes[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, 0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02,
      0x09, 0x38, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0x15, 0x00, 0x25, 0x01,
      0x09, 0x33, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02, 0x95, 0x07, 0x81, 0x03,
      0x05, 0x01, 0x26, 0x80, 0x07, 0x09, 0x30, 0x75, 0x10, 0x95, 0x01, 0x81,
      0x02, 0x26, 0x38, 0x04, 0x09, 0x31, 0x81, 0x02, 0xc0, 0x05, 0x0d, 0x09,
      0x22, 0xa1, 0x02, 0x09, 0x38, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0x15,
      0x00, 0x25, 0x01, 0x09, 0x33, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02, 0x95,
      0x07, 0x81, 0x03, 0x05, 0x01, 0x26, 0x80, 0x07, 0x09, 0x30, 0x75, 0x10,
      0x95, 0x01, 0x81, 0x02, 0x26, 0x38, 0x04, 0x09, 0x31, 0x81, 0x02, 0xc0,
      0xc0,
  };
  static_assert(sizeof bytes == 109);
  std::string descriptor(reinterpret_cast<const char*>(bytes), sizeof bytes);
  TouchLayout layout;
  assert(parse_descriptor(descriptor, &layout));
  assert(layout.width == 1920 && layout.height == 1080);
  assert(!parse_descriptor(descriptor, nullptr));
  assert(!parse_descriptor(descriptor + 'x', &layout));
  for (size_t i = 0; i < descriptor.size(); ++i) {
    assert(!parse_descriptor(std::string_view(descriptor).substr(0, i), &layout));
    descriptor[i] ^= 1;  // Every item matters, including matching maxima.
    assert(!parse_descriptor(descriptor, &layout));
    descriptor[i] ^= 1;
  }
  assert(layout.width == 1920 && layout.height == 1080);
  Contact contacts[2]{};
  std::string report("\x00\x01\xa5\x06\xb2\x01\x01\x00\x00\x00\x00\x00", 12);
  assert(decode_report(layout, report, contacts));
  assert(contacts[0].down && contacts[0].x == 1701.f / 1920 && contacts[0].y == 434.f / 1080);
  assert(!contacts[1].down);
  report.assign("\x00\x01\xc0\x03\x1c\x02\x01\x01\x80\x07\x38\x04", 12);
  assert(decode_report(layout, report, contacts));
  assert(contacts[0].down && contacts[0].x == .5f && contacts[0].y == .5f);
  assert(contacts[1].down && contacts[1].x == 1 && contacts[1].y == 1);
  report[1] = 0;
  assert(!decode_report({}, report, contacts));
  assert(!decode_report(layout, report + 'x', contacts));
  for (size_t i = 0; i < report.size(); ++i)
    assert(!decode_report(layout, std::string_view(report).substr(0, i), contacts));
  for (int i : {0, 6, 7, 8, 10}) {  // wrong slot, nonzero padding or beyond X/Y maximum
    std::string bad = report;
    ++bad[i];
    assert(!decode_report(layout, bad, contacts));
    assert(contacts[0].down && contacts[1].down);
  }
  assert(decode_report(layout, report, contacts) && !contacts[0].down && contacts[1].down);
  for (int i : {39, 90}) {
    descriptor[i] = 0;
    descriptor[i + 1] = 5;
  }
  assert(parse_descriptor(descriptor, &layout) && layout.width == 1280);
  descriptor[40] = descriptor[91] = 0;
  assert(!parse_descriptor(descriptor, &layout));

  // Steering-wheel / console physical buttons & rotary dial HID parser tests.
  assert(accepts_button_device(producer, "AirPlay", true));
  assert(!accepts_button_device("/usr/bin/other", "AirPlay", true));
  assert(!accepts_button_device(producer, "USB", true));
  assert(!accepts_button_device(producer, "AirPlay", false));

  // Must not misclassify the Digitizer touchscreen descriptor as a button device.
  ButtonLayout blayout{};
  assert(!parse_button_descriptor(std::string(reinterpret_cast<const char*>(bytes), sizeof bytes), &blayout));

  // Multi-report CarPlay steering wheel + telephony + rotary dial descriptor:
  // Report ID 1: Consumer (Play/Pause 0xCD, Next 0xB5, Prev 0xB6, Siri 0xCF, AC Home 0x223, AC Back 0x224) + 2 pad bits
  // Report ID 2: Telephony (Hook Switch 0x20, Drop 0x26, Phone Mute 0x2F) + 5 pad bits
  // Report ID 3: Generic Desktop D-Pad (Select 0x8D, Up 0x90, Down 0x91, Left 0x8F, Right 0x8E) + 3 pad bits + signed 8-bit Dial (0x37)
  static constexpr uint8_t wheel_desc[] = {
      // Collection 1: Consumer Control (Report ID 1)
      0x05, 0x0c,        // Usage Page (Consumer)
      0x09, 0x01,        // Usage (Consumer Control)
      0xa1, 0x01,        // Collection (Application)
      0x85, 0x01,        //   Report ID (1)
      0x15, 0x00, 0x25, 0x01,
      0x75, 0x01, 0x95, 0x06,
      0x09, 0xcd,        //   Play/Pause
      0x09, 0xb5,        //   Scan Next Track
      0x09, 0xb6,        //   Scan Previous Track
      0x09, 0xcf,        //   Voice Command (Siri)
      0x0a, 0x23, 0x02,  //   AC Home
      0x0a, 0x24, 0x02,  //   AC Back
      0x81, 0x02,        //   Input (Data, Var, Abs)
      0x75, 0x02, 0x95, 0x01,
      0x81, 0x03,        //   Input (Const)
      0xc0,              // End Collection
      // Collection 2: Telephony (Report ID 2)
      0x05, 0x0b,        // Usage Page (Telephony)
      0x09, 0x01,        // Usage (Phone)
      0xa1, 0x01,
      0x85, 0x02,        //   Report ID (2)
      0x75, 0x01, 0x95, 0x03,
      0x09, 0x20,        //   Hook Switch
      0x09, 0x26,        //   Drop
      0x09, 0x2f,        //   Phone Mute
      0x81, 0x02,
      0x75, 0x05, 0x95, 0x01,
      0x81, 0x03,
      0xc0,
      // Collection 3: Generic Desktop D-Pad + Rotary Dial (Report ID 3)
      0x05, 0x01,        // Usage Page (Generic Desktop)
      0x09, 0x08,        // Usage (Multi-axis Controller)
      0xa1, 0x01,
      0x85, 0x03,        //   Report ID (3)
      0x75, 0x01, 0x95, 0x05,
      0x09, 0x8d,        //   System Menu Select
      0x09, 0x90,        //   System Menu Up
      0x09, 0x91,        //   System Menu Down
      0x09, 0x8f,        //   System Menu Left
      0x09, 0x8e,        //   System Menu Right
      0x81, 0x02,
      0x75, 0x03, 0x95, 0x01,
      0x81, 0x03,
      0x15, 0x81, 0x25, 0x7f,
      0x75, 0x08, 0x95, 0x01,
      0x09, 0x37,        //   Dial (Relative)
      0x81, 0x06,        //   Input (Data, Var, Rel)
      0xc0,
  };
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(wheel_desc), sizeof wheel_desc), &blayout));
  assert(blayout.uses_report_ids && blayout.field_count == 15 && blayout.report_count == 3);
  assert(blayout.expected_bytes(1) == 2 && blayout.expected_bytes(2) == 2 && blayout.expected_bytes(3) == 3);

  ButtonState bstate{};
  KeyEdge edges[32]{};
  size_t edge_count = 0;

  // Press Siri (bit 3) + AC Home (bit 4) on Report ID 1.
  assert(decode_button_report(blayout, bstate, std::string_view("\x01\x18", 2), edges, edge_count));
  assert(edge_count == 2 && edges[0].page == 0x0c && edges[0].usage == 0xcf && edges[0].down);
  assert(edges[1].page == 0x0c && edges[1].usage == 0x223 && edges[1].down);
  // Repeating the same report produces zero duplicate edges.
  assert(decode_button_report(blayout, bstate, std::string_view("\x01\x18", 2), edges, edge_count));
  assert(edge_count == 0);
  // Release Siri, keep AC Home down.
  assert(decode_button_report(blayout, bstate, std::string_view("\x01\x10", 2), edges, edge_count));
  assert(edge_count == 1 && edges[0].page == 0x0c && edges[0].usage == 0xcf && !edges[0].down);

  // Telephony Hook Switch on Report ID 2.
  assert(decode_button_report(blayout, bstate, std::string_view("\x02\x01", 2), edges, edge_count));
  assert(edge_count == 1 && edges[0].page == 0x0b && edges[0].usage == 0x20 && edges[0].down);

  // Rotary dial +2 steps right (Report ID 3, buttons=0, dial=+2) -> 2 down/up pulses of 0x01/0x8E.
  assert(decode_button_report(blayout, bstate, std::string_view("\x03\x00\x02", 3), edges, edge_count));
  assert(edge_count == 4 && edges[0].page == 0x01 && edges[0].usage == 0x8e && edges[0].down && !edges[1].down);
  // Rotary dial -1 step left -> 1 down/up pulse of 0x01/0x8F.
  assert(decode_button_report(blayout, bstate, std::string_view("\x03\x00\xff", 3), edges, edge_count));
  assert(edge_count == 2 && edges[0].page == 0x01 && edges[0].usage == 0x8f && edges[0].down && !edges[1].down);

  // Reject wrong report lengths and unknown report IDs.
  assert(!decode_button_report(blayout, bstate, std::string_view("\x01", 1), edges, edge_count));
  assert(!decode_button_report(blayout, bstate, std::string_view("\x09\x00", 2), edges, edge_count));

  // Unplug / terminate releases all still-pressed buttons (AC Home + Hook Switch).
  release_all_buttons(blayout, bstate, edges, edge_count);
  assert(edge_count == 2 && bstate.pressed_mask == 0);
  assert(edges[0].page == 0x0c && edges[0].usage == 0x223 && !edges[0].down);
  assert(edges[1].page == 0x0b && edges[1].usage == 0x20 && !edges[1].down);

  // OEM factory CarPlay single-touch descriptor (Report ID 1, Tip Switch 0x42, In Range 0x32, 16-bit X/Y).
  static constexpr uint8_t oem_single_touch[] = {
      0x05, 0x0d,        // Usage Page (Digitizer)
      0x09, 0x04,        // Usage (Touch Screen)
      0xa1, 0x01,        // Collection (Application)
      0x85, 0x01,        //   Report ID (1)
      0x09, 0x22,        //   Usage (Finger)
      0xa1, 0x02,        //   Collection (Logical)
      0x09, 0x42,        //     Usage (Tip Switch)
      0x09, 0x32,        //     Usage (In Range)
      0x15, 0x00, 0x25, 0x01,
      0x75, 0x01, 0x95, 0x02,
      0x81, 0x02,        //     Input (Data, Var, Abs)
      0x75, 0x06, 0x95, 0x01,
      0x81, 0x03,        //     Input (Const)
      0x05, 0x01,        //     Usage Page (Generic Desktop)
      0x15, 0x00, 0x26, 0xa0, 0x05,  // Logical Max 1440
      0x75, 0x10, 0x95, 0x01,
      0x09, 0x30,        //     Usage (X)
      0x81, 0x02,
      0x26, 0x1c, 0x02,  //     Logical Max 540
      0x09, 0x31,        //     Usage (Y)
      0x81, 0x02,
      0xc0,              //   End Collection
      0xc0,              // End Collection
  };
  TouchLayout oem_layout{};
  assert(parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(oem_single_touch), sizeof oem_single_touch),
      &oem_layout));
  assert(oem_layout.uses_report_ids && oem_layout.report_id == 1 && oem_layout.report_bytes == 6);
  assert(oem_layout.slot_count == 1 && oem_layout.width == 1440 && oem_layout.height == 540);
  Contact oem_contacts[kMaxTouchSlots]{};
  uint8_t oem_mask = 0;
  bool oem_serial = false;
  // Report ID 1, tip+range=0x03, x=720 (0x02d0), y=270 (0x010e)
  assert(decode_report_contacts(oem_layout, std::string_view("\x01\x03\xd0\x02\x0e\x01", 6),
                                oem_contacts, oem_mask, oem_serial));
  assert(!oem_serial && oem_mask == 1 && oem_contacts[0].down);
  assert(oem_contacts[0].x == 0.5f && oem_contacts[0].y == 0.5f);
  // Lift (tip=0, in_range=1 -> down=false)
  assert(decode_report_contacts(oem_layout, std::string_view("\x01\x02\xd0\x02\x0e\x01", 6),
                                oem_contacts, oem_mask, oem_serial));
  assert(!oem_contacts[0].down);

  // OEM rotary knob with Button 1 (0x09/0x01 -> Consumer Menu Pick 0x0C/0x41), Wheel (0x01/0x38), Hat Switch (0x01/0x39).
  static constexpr uint8_t oem_knob[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x05, 0x09, 0x19, 0x01, 0x29, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x04, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x03, 0x95, 0x01, 0x81, 0x03,
      0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
      0xc0,
  };
  ButtonLayout knob_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(oem_knob), sizeof oem_knob), &knob_layout));
  ButtonState knob_state{};
  ScrollDelta scroll{};
  // Button 1 down (bit0=1), Hat=0 (Up, bits 1..4 = 0), Wheel=+3
  assert(decode_button_report_ex(knob_layout, knob_state, std::string_view("\x01\x03", 2),
                                 edges, edge_count, &scroll));
  assert(scroll.y == 3 && scroll.z == 0);
  assert(edge_count == 2 && edges[0].page == 0x0c && edges[0].usage == 0x41 && edges[0].down);
  assert(edges[1].page == 0x01 && edges[1].usage == 0x90 && edges[1].down);

  // OEM steering wheel & console descriptor using:
  // - 8-bit boolean button (Consumer AC Back 0x0224)
  // - 16-bit Consumer Control Array (up to 2 simultaneous usages, e.g. Menu Pick 0x41, Siri 0xCF)
  // - Signed 8-bit X/Y 4-way joystick axes (-1/0/+1 -> D-Pad Up/Down/Right/Left)
  // - 4-bit signed relative Dial (0x01/0x37) + 4-bit padding
  static constexpr uint8_t oem_rich_ctrl[] = {
      0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01,
      // 8-bit boolean button: AC Back (0x0224)
      0x0a, 0x24, 0x02, 0x15, 0x00, 0x25, 0x01, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      // Consumer Array: 2 x 16-bit
      0x15, 0x00, 0x26, 0xff, 0x02, 0x19, 0x00, 0x2a, 0xff, 0x02, 0x75, 0x10, 0x95, 0x02, 0x81, 0x00,
      // Signed 8-bit X (0x30) and Y (0x31) joystick axes (-1..+1)
      0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0xff, 0x25, 0x01, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02,
      // 4-bit signed relative Dial (0x37) + 4-bit constant pad
      0x09, 0x37, 0x15, 0xf8, 0x25, 0x07, 0x75, 0x04, 0x95, 0x01, 0x81, 0x06,
      0x75, 0x04, 0x95, 0x01, 0x81, 0x03,
      0xc0,
  };
  ButtonLayout rich_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(oem_rich_ctrl), sizeof oem_rich_ctrl),
      &rich_layout));
  assert(rich_layout.expected_bytes(0) == 8);
  ButtonState rich_state{};
  // Press 8-bit AC Back=1, Array=[0x00cf (Siri), 0x0041 (Menu Pick)], X=+1 (Right), Y=-1 (Up), Dial=-2 (0x0e in 4-bit)
  static constexpr uint8_t rich_pkt1[8] = {0x01, 0xcf, 0x00, 0x41, 0x00, 0x01, 0xff, 0x0e};
  assert(decode_button_report_ex(rich_layout, rich_state,
                                 std::string_view(reinterpret_cast<const char*>(rich_pkt1), sizeof rich_pkt1),
                                 edges, edge_count, &scroll));
  assert(scroll.x == 0 && scroll.y == 0 && scroll.z == -2);
  assert(edge_count == 5);
  assert(edges[0].page == 0x0c && edges[0].usage == 0x224 && edges[0].down);
  assert(edges[1].page == 0x01 && edges[1].usage == 0x90 && edges[1].down);  // Up (-Y)
  assert(edges[2].page == 0x01 && edges[2].usage == 0x92 && edges[2].down);  // Right (+X)
  assert(edges[3].page == 0x0c && edges[3].usage == 0xcf && edges[3].down);  // Siri
  assert(edges[4].page == 0x0c && edges[4].usage == 0x41 && edges[4].down);  // Menu Pick
  // Release Menu Pick only, keep Siri + AC Back + axes, then verify release_all_buttons cleans everything.
  static constexpr uint8_t rich_pkt2[8] = {0x01, 0xcf, 0x00, 0x00, 0x00, 0x01, 0xff, 0x00};
  assert(decode_button_report_ex(rich_layout, rich_state,
                                 std::string_view(reinterpret_cast<const char*>(rich_pkt2), sizeof rich_pkt2),
                                 edges, edge_count, &scroll));
  assert(scroll.z == 0 && edge_count == 1);
  assert(edges[0].page == 0x0c && edges[0].usage == 0x41 && !edges[0].down);
  release_all_buttons(rich_layout, rich_state, edges, edge_count);
  assert(edge_count == 4 && rich_state.pressed_mask == 0 && rich_state.axis_dir_mask == 0 &&
         rich_state.array_count == 0);

  // BMW-style signed 8-bit (-127..+127) X/Y joystick axes: ignore small analog zero-drift
  // (|v| < 15) while triggering cleanly on >= 15 and full deflection (+/-127).
  static constexpr uint8_t bmw_axes_ctrl[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02,
      0xc0,
  };
  ButtonLayout bmw_axes_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(bmw_axes_ctrl), sizeof bmw_axes_ctrl),
      &bmw_axes_layout));
  ButtonState bmw_axes_state{};
  // Small drift (+3, -5) must stay in the deadzone.
  assert(decode_button_report_ex(bmw_axes_layout, bmw_axes_state, std::string_view("\x03\xfb", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);
  // Intentional deflection (X=+16 -> Right, Y=-127 -> Up).
  assert(decode_button_report_ex(bmw_axes_layout, bmw_axes_state, std::string_view("\x10\x81", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2);
  assert(edges[0].page == 0x01 && edges[0].usage == 0x90 && edges[0].down);  // Up
  assert(edges[1].page == 0x01 && edges[1].usage == 0x92 && edges[1].down);  // Right
  // Return near center (+2, -2) releases both directions.
  assert(decode_button_report_ex(bmw_axes_layout, bmw_axes_state, std::string_view("\x02\xfe", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2 && !edges[0].down && !edges[1].down);

  puts("CarPlay touchscreen + buttons/dial: HID layout, reports and bounds passed");
}
