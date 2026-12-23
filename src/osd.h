#pragma once

namespace le {

// Click-through status strip on the desktop mirror. Useless inside the headset,
// which is exactly why it must never take focus or steal a click.
void osdStart();
void osdStop();

}
