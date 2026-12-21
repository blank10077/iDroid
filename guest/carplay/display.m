// SPDX-License-Identifier: GPL-3.0-or-later
// Built only for the opt-in display plugin. The kernel selects camera.sock
// mode 8 and checks the guest and executable before handing out the stream.
#include "ftvc.h"
#include <fcntl.h>

static int openCarPlayStream(int width, int height, unsigned *fps) {
  (void)width;
  (void)height;
  *fps = 30;  // VideoEncoderLink's nominal clock, independent of the display refresh
  return open("/dev/idroid-carplay-encoder", O_RDWR | O_CLOEXEC);
}

__attribute__((constructor)) static void registerCarPlayDisplay(void) {
  idroidRegisterFtvcEncoder(openCarPlayStream);
}
