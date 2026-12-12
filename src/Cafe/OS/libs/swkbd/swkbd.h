#include "Cafe/OS/RPL/COSModule.h"

void swkbd_pollGamePadKeyboard();
void swkbd_render(bool mainWindow);
bool swkbd_hasKeyboardInputHook();
bool swkbd_shouldMirrorKeyboard();
void swkbd_keyInput(uint32 keyCode);

namespace swkbd
{
	COSModule* GetModule();
}
