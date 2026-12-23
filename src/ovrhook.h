#pragma once

namespace le {

// Blocks until the Oculus runtime module shows up, then detours the single
// export every Oculus-native engine has to call to learn where the head is.
bool installRuntimeHook();
void removeRuntimeHook();

}
