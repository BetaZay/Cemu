#include "Cafe/OS/common/OSCommon.h"
#include "BaristaKeyboard.h"
#include "swkbd.h"
#include "Cafe/HW/Latte/ISA/RegDefines.h"
#include "Cafe/OS/libs/gx2/GX2.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteDraw.h"

#include "Cafe/HW/Latte/Renderer/Renderer.h"

#include <atomic>
#include <imgui.h>
#include "imgui/imgui_extension.h"
#include "util/helpers/helpers.h"
#include "resource/IconsFontAwesome5.h"

#define SWKBD_FORM_STRING_MAX_LENGTH	(4096) // counted in 16-bit characters

#define SWKBD_STATE_BLANK				(0)	// not visible
#define SWKBD_STATE_APPEARING			(1)	// fade-in ?
#define SWKBD_STATE_DISPLAYED			(2)	// visible
#define SWKBD_STATE_DISAPPEARING		(3)	// fade-out ?

typedef struct  
{
	uint32 ukn00; // constructor?
	uint32 ukn04; // destructor?
	uint32 ukn08; // ?
	MEMPTR<void> changeString; // some function address
}SwkbdIEventReceiverVTable_t;

typedef struct  
{
	MEMPTR<SwkbdIEventReceiverVTable_t> vTable;
	// todo - more elements? (currently separated from this struct)
}SwkbdIEventReceiver_t;

struct swkbdReceiverArg_t
{
	MEMPTR<SwkbdIEventReceiver_t> IEventReceiver;
	MEMPTR<sint16be> stringBuf;
	sint32be stringBufSize;
	sint32be fixedCharLimit;
	sint32be cursorPos;
	sint32be selectFrom;
};

typedef struct  
{
	uint32 ukn000;
	uint32 controllerType;
	uint32 keyboardMode; // guessed
	uint32 ukn00C;
	uint32 ukn010;
	uint32 ukn014;
	uint32 ukn018;
	uint32 ukn01C; // ok string?
	uint32 ukn020[4];
	uint32 ukn030[4];
	uint32 ukn040[4];
	uint32 ukn050[4];
	uint32 ukn060[4];
	uint32 ukn070[4];
	uint32 ukn080[4];
	uint32 ukn090[4];
	uint32 ukn0A0;
	uint32 ukn0A4;
	//uint32 ukn0A8;
	//MEMPTR<SwkbdIEventReceiver_t> IEventReceiver;
	swkbdReceiverArg_t receiverArg;
}SwkbdKeyboardArg_t;

typedef struct  
{
	// this structure resides in PPC addressable memory space
	wchar_t formStringBuffer[SWKBD_FORM_STRING_MAX_LENGTH];
	sint32 formStringLength;
	// big endian version of the string buffer (converted whenever GetInputFormString is called)
	uint16 formStringBufferBE[SWKBD_FORM_STRING_MAX_LENGTH];
	bool isActive; // set when SwkbdAppearInputForm() is called
	//bool isDisplayed; // set when keyboard is rendering
	bool decideButtonWasPressed; // set to false when keyboard appears, and set to true when enter is pressed. Remains on true after the keyboard is disappeared (todo: Investigate how this really works)
	// keyboard only mode (no input form)
	bool keyboardOnlyMode;
	SwkbdKeyboardArg_t keyboardArg;
	// input form appear args
	sint32 maxTextLength;
	// imgui keyboard drawing stuff
	bool shiftActivated;
	bool returnState;
	bool cancelState;
	
}swkbdInternalState_t;

swkbdInternalState_t* swkbdInternalState = NULL;

void swkbd_inputStringChanged();
void swkbd_finishInput();

namespace
{
	// Emulated calls, wx key events and the renderer all access the same form.
	std::mutex s_keyboardMutex;
	swkbd::BaristaKeyboard s_gamePadKeyboard;

	// Also poll on VPADRead for games that only wait for a receiver callback.
	// With no active request the controller path need not lock the keyboard.
	std::atomic_bool s_pollGamePad{false};

	void StopGamePadKeyboard()
	{
		s_pollGamePad = false;
		s_gamePadKeyboard.Cancel();
	}

	void TryOpenGamePadKeyboard()
	{
		const auto& state = *swkbdInternalState;
		if (state.maxTextLength <= 0 || !BaristaAppHook::CaptureSession().first)
			return; // Wait for the receiver or the first AppHook connection.
		const auto* begin = state.formStringBuffer;
		s_gamePadKeyboard.Open(std::u16string(begin, begin + state.formStringLength), state.maxTextLength);
		s_pollGamePad = s_gamePadKeyboard.Pending();
		cemuLog_log(LogType::Force, "Barista keyboard: {} {}", state.keyboardOnlyMode ? "receiver" : "form",
			s_gamePadKeyboard.Pending() ? "requested" : "unavailable, using Cemu");
	}

	void StartGamePadKeyboard()
	{
		s_gamePadKeyboard.Cancel();
		s_pollGamePad = true;
		TryOpenGamePadKeyboard();
	}

	void LoadKeyboardReceiver()
	{
		auto& state = *swkbdInternalState;
		const auto& receiver = state.keyboardArg.receiverArg;
		state.maxTextLength = swkbd::ReceiverLimit(receiver.stringBufSize, receiver.fixedCharLimit,
			SWKBD_FORM_STRING_MAX_LENGTH);
		const auto* initial = receiver.stringBuf.GetPtr();
		auto& length = state.formStringLength;
		length = 0;
		while (initial && length < state.maxTextLength && initial[length] != 0)
		{
			state.formStringBuffer[length] = static_cast<uint16>(initial[length]);
			++length;
		}
		state.formStringBuffer[length] = 0;
	}

	void PollGamePadKeyboard()
	{
		if (!s_pollGamePad)
			return;
		if (!s_gamePadKeyboard.Pending())
		{
			TryOpenGamePadKeyboard();
			return;
		}
		auto submitted = s_gamePadKeyboard.Poll();
		if (s_gamePadKeyboard.Pending())
			return;
		s_pollGamePad = false;
		if (!submitted)
		{
			cemuLog_log(LogType::Force, "Barista keyboard: returning to Cemu");
			return;
		}
		cemuLog_log(LogType::Force, "Barista keyboard: submitted");

		// The guest stores UTF-16 units even on hosts with 32-bit wchar_t.
		std::copy(submitted->begin(), submitted->end(), swkbdInternalState->formStringBuffer);
		swkbdInternalState->formStringLength = static_cast<sint32>(submitted->size());
		swkbdInternalState->formStringBuffer[submitted->size()] = 0;
		swkbd_inputStringChanged();
		swkbd_finishInput();
	}
}

void swkbd_pollGamePadKeyboard()
{
	if (!s_pollGamePad.load(std::memory_order_relaxed))
		return;
	std::lock_guard lock(s_keyboardMutex);
	PollGamePadKeyboard();
}

void swkbdExport_SwkbdCreate(PPCInterpreter_t* hCPU)
{
	std::lock_guard lock(s_keyboardMutex);
	cemuLog_logDebug(LogType::Force, "swkbd.SwkbdCreate(0x{:08x},0x{:08x},0x{:08x},0x{:08x})", hCPU->gpr[3], hCPU->gpr[4], hCPU->gpr[5], hCPU->gpr[6]);
	if( swkbdInternalState == NULL )
	{
		MPTR swkbdInternalStateMPTR = coreinit_allocFromSysArea(sizeof(swkbdInternalState_t), 4);
		swkbdInternalState = (swkbdInternalState_t*)memory_getPointerFromVirtualOffset(swkbdInternalStateMPTR);
		memset(swkbdInternalState, 0x00, sizeof(swkbdInternalState_t));
	}
	osLib_returnFromFunction(hCPU, 0); // should return true?
}

void swkbdExport_SwkbdGetStateKeyboard(PPCInterpreter_t* hCPU)
{
	std::lock_guard lock(s_keyboardMutex);
	PollGamePadKeyboard();
	uint32 r = SWKBD_STATE_BLANK;
	if( swkbdInternalState->isActive )
		r = SWKBD_STATE_DISPLAYED;
	osLib_returnFromFunction(hCPU, r);
}

void swkbdExport_SwkbdGetStateInputForm(PPCInterpreter_t* hCPU)
{
	std::lock_guard lock(s_keyboardMutex);
	PollGamePadKeyboard();
	//debug_printf("SwkbdGetStateInputForm__3RplFv LR: %08x\n", hCPU->sprNew.LR);
	uint32 r = SWKBD_STATE_BLANK;
	if( swkbdInternalState->isActive )
		r = SWKBD_STATE_DISPLAYED;
	osLib_returnFromFunction(hCPU, r);
}

//ReceiverArg:
//+0x00	IEventReceiver*
//+0x04	stringBuf
//+ 0x08	stringBufSize
//+ 0x0C	fixedCharNumLimit(-1)
//+ 0x10	cursorPos
//+ 0x14	selectFrom(-1)
//
//IEventReceiver:
//+0x00 IEventReceiver_vTable*
//+0x04 ?
//+0x08 ?
//+0x0C ?
//
//IEventReceiver_vTable :
//	+0x00 ?
//	+0x04 ?
//	+0x08 ?
//	+0x0C	functionPtr onDirtyString(const DirtyInfo& info) = 0; ->DirtyInfo is just two DWORDs.From and to ?
//	?


typedef struct  
{
	MPTR vTable; // guessed
}swkdbIEventReceiver_t;

typedef struct  
{
	uint32 ukn00;
	uint32 ukn04;
	uint32 ukn08;
	MPTR   onDirtyString;
}swkdbIEventReceiverVTable_t;

void swkbdExport_SwkbdSetReceiver(PPCInterpreter_t* hCPU)
{
	std::lock_guard lock(s_keyboardMutex);
	debug_printf("SwkbdSetReceiver(0x%08x)\n", hCPU->gpr[3]);
	swkbdReceiverArg_t* receiverArg = (swkbdReceiverArg_t*)memory_getPointerFromVirtualOffset(hCPU->gpr[3]);

	if(swkbdInternalState == nullptr)
	{
		osLib_returnFromFunction(hCPU, 0);
		return;
	}

	auto& receiver = swkbdInternalState->keyboardArg.receiverArg;
	const bool changed = receiver.stringBuf.GetMPTR() != receiverArg->stringBuf.GetMPTR() ||
		receiver.stringBufSize != receiverArg->stringBufSize || receiver.fixedCharLimit != receiverArg->fixedCharLimit;
	receiver = *receiverArg;
	// Some titles attach their text buffer after requesting a keyboard.
	// Cursor updates on the same receiver must not reset an in-flight edit.
	if (changed && swkbdInternalState->isActive && swkbdInternalState->keyboardOnlyMode &&
		!swkbdInternalState->decideButtonWasPressed)
	{
		LoadKeyboardReceiver();
		if (s_pollGamePad)
			StartGamePadKeyboard();
	}

	osLib_returnFromFunction(hCPU, 0);
}

typedef struct  
{
	/* +0x00 */ uint32 ukn00;
	/* +0x04 */ uint32 ukn04;
	/* +0x08 */ uint32 ukn08;
	/* +0x0C */ uint32 ukn0C;
	/* +0x10 */ uint32 ukn10;
	/* +0x14 */ uint32 ukn14;
	/* +0x18 */ uint32 ukn18;
	/* +0x1C */ uint32 ukn1C; // pointer to OK string
	/* +0x20 */ uint32 ukn20[4];
	/* +0x30 */ uint32 ukn30[4];
	/* +0x40 */ uint32 ukn40[4];
	/* +0x50 */ uint32 ukn50[4];
	/* +0x60 */ uint32 ukn60[4];
	/* +0x70 */ uint32 ukn70[4];
	/* +0x80 */ uint32 ukn80[4];
	/* +0x90 */ uint32 ukn90[4];
	/* +0xA0 */ uint32 uknA0[4];
	/* +0xB0 */ uint32 uknB0[4];
	/* +0xC0 */ uint32 inputFormType;
	/* +0xC4 */ uint32be cursorIndex;
	/* +0xC8 */ MEMPTR<uint16be> initialText;
	/* +0xCC */ MEMPTR<uint16be> infoText;
	/* +0xD0 */ uint32be maxTextLength;

}swkbdAppearArg_t;

static_assert(offsetof(swkbdAppearArg_t, cursorIndex) == 0xC4, "appearArg.cursorIndex has invalid offset");

void swkbdExport_SwkbdAppearInputForm(PPCInterpreter_t* hCPU)
{
	std::lock_guard lock(s_keyboardMutex);
	ppcDefineParamStructPtr(appearArg, swkbdAppearArg_t, 0);
	cemuLog_logDebug(LogType::Force, "SwkbdAppearInputForm__3RplFRCQ3_2nn5swkbd9AppearArg");
	swkbdInternalState->formStringLength = 0;
	swkbdInternalState->isActive = true;
	swkbdInternalState->decideButtonWasPressed = false;
	swkbdInternalState->keyboardOnlyMode = false;

	// setup max text length
	swkbdInternalState->maxTextLength = (sint32)(uint32)appearArg->maxTextLength;
	if (swkbdInternalState->maxTextLength <= 0)
		swkbdInternalState->maxTextLength = SWKBD_FORM_STRING_MAX_LENGTH - 1;
	else
		swkbdInternalState->maxTextLength = std::min(swkbdInternalState->maxTextLength, SWKBD_FORM_STRING_MAX_LENGTH - 1);
	// Copy only the bounded text. The guest's initial string may fill the
	// whole form, and a previous form may have been longer.
	const auto* initial = appearArg->initialText.GetPtr();
	auto& length = swkbdInternalState->formStringLength;
	while (initial && length < swkbdInternalState->maxTextLength && initial[length] != 0)
	{
		swkbdInternalState->formStringBuffer[length] = static_cast<uint16>(initial[length]);
		++length;
	}
	swkbdInternalState->formStringBuffer[length] = 0;
	StartGamePadKeyboard();
	osLib_returnFromFunction(hCPU, 1);
}

void swkbdExport_SwkbdAppearKeyboard(PPCInterpreter_t* hCPU)
{
	std::lock_guard lock(s_keyboardMutex);
	cemuLog_logDebug(LogType::Force, "SwkbdAppearKeyboard__3RplFRCQ3_2nn5swkbd11KeyboardArg");
	SwkbdKeyboardArg_t* keyboardArg = (SwkbdKeyboardArg_t*)memory_getPointerFromVirtualOffset(hCPU->gpr[3]);

	uint32 argPtr = hCPU->gpr[3];
	for(sint32 i=0; i<0x180; i += 4)
	{
		debug_printf("+0x%03x: 0x%08x\n", i, memory_readU32(argPtr+i));
	}

	swkbdInternalState->isActive = true;
	swkbdInternalState->keyboardOnlyMode = true;
	swkbdInternalState->decideButtonWasPressed = false;
	swkbdInternalState->keyboardArg = *keyboardArg;
	LoadKeyboardReceiver();
	StartGamePadKeyboard();
	osLib_returnFromFunction(hCPU, 1);
}

void swkbdExport_SwkbdDisappearInputForm(PPCInterpreter_t* hCPU)
{
	std::lock_guard lock(s_keyboardMutex);
	StopGamePadKeyboard();
	debug_printf("SwkbdDisappearInputForm__3RplFv LR: %08x\n", hCPU->spr.LR);
	swkbdInternalState->isActive = false;
	osLib_returnFromFunction(hCPU, 1);
}

void swkbdExport_SwkbdDisappearKeyboard(PPCInterpreter_t* hCPU)
{
	std::lock_guard lock(s_keyboardMutex);
	StopGamePadKeyboard();
	debug_printf("SwkbdDisappearKeyboard__3RplFv LR: %08x\n", hCPU->spr.LR);
	swkbdInternalState->isActive = false;
	osLib_returnFromFunction(hCPU, 1);
}

void swkbdExport_SwkbdGetInputFormString(PPCInterpreter_t* hCPU)
{
	std::lock_guard lock(s_keyboardMutex);
	PollGamePadKeyboard();
	for(sint32 i=0; i<swkbdInternalState->formStringLength; i++)
	{
		swkbdInternalState->formStringBufferBE[i] = _swapEndianU16(swkbdInternalState->formStringBuffer[i]);
	}
	swkbdInternalState->formStringBufferBE[swkbdInternalState->formStringLength] = '\0';
	osLib_returnFromFunction(hCPU, memory_getVirtualOffsetFromPointer(swkbdInternalState->formStringBufferBE));
}

void swkbdExport_SwkbdIsDecideOkButton(PPCInterpreter_t* hCPU)
{
	std::lock_guard lock(s_keyboardMutex);
	PollGamePadKeyboard();
	if (swkbdInternalState->decideButtonWasPressed)
		osLib_returnFromFunction(hCPU, 1);
	else
		osLib_returnFromFunction(hCPU, 0);
}

typedef struct  
{
	uint32be ukn00;
	uint32be ukn04;
	uint32be ukn08;
	uint32be ukn0C;
	uint32be ukn10;
	uint32be ukn14;
	uint8 ukn18;
	// there might be padding here?
}SwkbdDrawStringInfo_t;

static_assert(sizeof(SwkbdDrawStringInfo_t) != 0x19, "SwkbdDrawStringInfo_t has invalid size");

void swkbdExport_SwkbdGetDrawStringInfo(PPCInterpreter_t* hCPU)
{
	cemuLog_logDebug(LogType::Force, "SwkbdGetDrawStringInfo(0x{:08x})", hCPU->gpr[3]);
	ppcDefineParamStructPtr(drawStringInfo, SwkbdDrawStringInfo_t, 0);

	drawStringInfo->ukn00 = -1;
	drawStringInfo->ukn04 = -1;
	drawStringInfo->ukn08 = -1;
	drawStringInfo->ukn0C = -1;
	drawStringInfo->ukn10 = -1;
	drawStringInfo->ukn14 = -1;
	drawStringInfo->ukn18 = 0;

	osLib_returnFromFunction(hCPU, 0);
}

void swkbdExport_SwkbdInitLearnDic(PPCInterpreter_t* hCPU)
{
	cemuLog_logDebug(LogType::Force, "SwkbdInitLearnDic(0x{:08x})", hCPU->gpr[3]);
	// todo

	// this has to fail (at least once?) or MH3U will not boot
	osLib_returnFromFunction(hCPU, 1);
}

bool isNeedCalc0 = true;
bool isNeedCalc1 = true;

void swkbdExport_SwkbdIsNeedCalcSubThreadFont(PPCInterpreter_t* hCPU)
{
	// SwkbdIsNeedCalcSubThreadFont__3RplFv
	bool r = false;
	osLib_returnFromFunction(hCPU, r?1:0);
}

void swkbdExport_SwkbdIsNeedCalcSubThreadPredict(PPCInterpreter_t* hCPU)
{
	// SwkbdIsNeedCalcSubThreadPredict__3RplFv
	bool r = false;

	osLib_returnFromFunction(hCPU, r?1:0);
}

static void KeyInputLocked(uint32 keyCode);
void swkbd_render(bool mainWindow)
{
	std::lock_guard lock(s_keyboardMutex);
	// The physical keyboard owns drawing and input until it falls back.
	if (!swkbdInternalState || !swkbdInternalState->isActive ||
		swkbdInternalState->decideButtonWasPressed || s_gamePadKeyboard.Pending())
		return;
	
	auto& io = ImGui::GetIO();
	const auto font = ImGui_GetFont(48.0f);
	const auto textFont = ImGui_GetFont(24.0f);
	if (!font || !textFont)
		return;

	const auto kPopupFlags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings;

	ImGui::PushStyleColor(ImGuiCol_WindowBg, 0);

	ImGui::SetNextWindowPos({ 0,0 }, ImGuiCond_Always);
	ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 0,0 });
	ImGui::SetNextWindowBgAlpha(0.8f);
	ImGui::Begin("Background overlay", nullptr, kPopupFlags | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBringToFrontOnFocus);
	ImGui::End();
	ImGui::PopStyleVar(2);

	ImVec2 position = { io.DisplaySize.x / 2.0f, io.DisplaySize.y / 3.0f };
	ImVec2 pivot = { 0.5f, 0.5f };

	const auto button_len = font->GetCharAdvance('W');
	const float len = button_len * std::max(4, std::max(swkbdInternalState->maxTextLength, (sint32)swkbdInternalState->keyboardArg.receiverArg.stringBufSize));

	ImVec2 box_size = { std::min(io.DisplaySize.x * 0.9f, len + 90), 0 };
	ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
	ImGui::SetNextWindowSize(box_size, ImGuiCond_Always);
	ImGui::SetNextWindowBgAlpha(0.9f);
	ImGui::PushFont(font);
	if (ImGui::Begin("Keyboard Input", nullptr, kPopupFlags))
	{
		ImGui::Text("%s", _utf8WrapperPtr(ICON_FA_KEYBOARD));
		ImGui::SameLine(70);
		auto text = boost::nowide::narrow(fmt::format(L"{}", swkbdInternalState->formStringBuffer));

		static std::chrono::steady_clock::time_point s_last_tick = tick_cached();
		static bool s_blink_state = false;
		const auto now = tick_cached();

		if (std::chrono::duration_cast<std::chrono::milliseconds>(now - s_last_tick).count() >= 500)
		{
			s_blink_state = !s_blink_state;
			s_last_tick = now;
		}

		if (s_blink_state)
			text += "|";

		ImGui::PushTextWrapPos();
		ImGui::TextUnformatted(text.c_str(), text.c_str() + text.size());
		ImGui::PopTextWrapPos();

		position.y += ImGui::GetWindowSize().y + 100.0f;
	}
	ImGui::End();
	ImGui::PopFont();

	ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
	//ImGui::SetNextWindowSize({ io.DisplaySize.x * 0.9f , 0.0f}, ImGuiCond_Always);
	ImGui::SetNextWindowBgAlpha(0.9f);
	ImGui::PushFont(textFont);

	if (ImGui::Begin(fmt::format("Software keyboard##SoftwareKeyboard{}",mainWindow).c_str(), nullptr, kPopupFlags))
	{
		if(swkbdInternalState->shiftActivated)
		{
			const char* keys[] =
			{
				"#", "[", "]", "$", "%", "^", "&", "*", "(", ")", "_", _utf8WrapperPtr(ICON_FA_ARROW_CIRCLE_LEFT), "\n",
				"Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "@", "\n",
				"A", "S", "D", "F", "G", "H", "J", "K", "L", ";", "\"", "\n",
				"Z", "X", "C", "V", "B", "N", "M", "<", ">", "+", "=", "\n",
				_utf8WrapperPtr(ICON_FA_ARROW_UP), " ", _utf8WrapperPtr(ICON_FA_CHECK)
			};
			for (auto key : keys)
			{
				if (*key != '\n')
				{
					if (ImGui::Button(key, { *key == ' ' ? 537 : (button_len + 5), 0}))
					{
						if (strcmp(key, _utf8WrapperPtr(ICON_FA_ARROW_CIRCLE_LEFT)) == 0)
							KeyInputLocked(8);
						else if (strcmp(key, _utf8WrapperPtr(ICON_FA_ARROW_UP)) == 0)
							swkbdInternalState->shiftActivated = !swkbdInternalState->shiftActivated;
						else if (strcmp(key, _utf8WrapperPtr(ICON_FA_CHECK)) == 0)
							KeyInputLocked(13);
						else
							KeyInputLocked(*key);
					}

					ImGui::SameLine();
				}
				else
					ImGui::NewLine();
			}
		}
		else
		{
			const char* keys[] =
			{
				"1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", _utf8WrapperPtr(ICON_FA_ARROW_CIRCLE_LEFT), "\n",
				"q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "/", "\n",
				"a", "s", "d", "f", "g", "h", "j", "k", "l", ":", "'", "\n",
				"z", "x", "c", "v", "b", "n", "m", ",", ".", "?", "!", "\n",
				_utf8WrapperPtr(ICON_FA_ARROW_UP), " ", _utf8WrapperPtr(ICON_FA_CHECK)
			};
			for (auto key : keys)
			{
				if (*key != '\n')
				{
					if (ImGui::Button(key, { *key == ' ' ? 537 : (button_len + 5), 0 }))
					{
						if (strcmp(key, _utf8WrapperPtr(ICON_FA_ARROW_CIRCLE_LEFT)) == 0)
							KeyInputLocked(8);
						else if (strcmp(key, _utf8WrapperPtr(ICON_FA_ARROW_UP)) == 0)
							swkbdInternalState->shiftActivated = !swkbdInternalState->shiftActivated;
						else if (strcmp(key, _utf8WrapperPtr(ICON_FA_CHECK)) == 0)
							KeyInputLocked(13);
						else
							KeyInputLocked(*key);
					}

					ImGui::SameLine();
				}
				else
					ImGui::NewLine();
			}
		}
		ImGui::NewLine();
	}
	ImGui::End();

	if (io.NavInputs[ImGuiNavInput_Cancel] > 0)
	{
		if(!swkbdInternalState->cancelState)
			KeyInputLocked(8); // backspace
		swkbdInternalState->cancelState = true;
	}
	else
		swkbdInternalState->cancelState = false;

	if (io.NavInputs[ImGuiNavInput_Input] > 0)
	{
		if (!swkbdInternalState->returnState)
			KeyInputLocked(13); // return
		swkbdInternalState->returnState = true;
	}
	else
		swkbdInternalState->returnState = false;

	ImGui::PopFont();
	ImGui::PopStyleColor();
}

bool swkbd_hasKeyboardInputHook()
{
	std::lock_guard lock(s_keyboardMutex);
	return swkbdInternalState && swkbdInternalState->isActive;
}

bool swkbd_shouldMirrorKeyboard()
{
	std::lock_guard lock(s_keyboardMutex);
	// Barista draws native prompts over the regular DRC stream. Rasterize
	// Cemu's keyboard only when it is handling the prompt itself.
	return swkbdInternalState && swkbdInternalState->isActive &&
		!swkbdInternalState->decideButtonWasPressed && !s_gamePadKeyboard.Pending();
}

void swkbd_finishInput()
{
	swkbdInternalState->decideButtonWasPressed = true; // currently we always accept the input
}

typedef struct  
{
	uint32be beginIndex;
	uint32be endIndex;
}changeStringParam_t;

SysAllocator<changeStringParam_t> _changeStringParam;

void swkbd_inputStringChanged()
{
	if( true )//swkbdInternalState->keyboardOnlyMode )
	{
		// write changed string to application's string buffer
		sint32 stringBufferSize = swkbdInternalState->keyboardArg.receiverArg.stringBufSize; // in 2-byte words
		if (stringBufferSize > 1 && swkbdInternalState->keyboardArg.receiverArg.stringBuf)
		{
			stringBufferSize--; // don't count the null-termination character
			const auto stringBufferBE = swkbdInternalState->keyboardArg.receiverArg.stringBuf.GetPtr();
			sint32 copyLength = std::min((sint32)stringBufferSize, swkbdInternalState->formStringLength);
			for(sint32 i=0; i<copyLength; i++)
			{
				stringBufferBE[i] = swkbdInternalState->formStringBuffer[i];
			}
			stringBufferBE[copyLength] = '\0';

			//swkbdInternalState->keyboardArg.cursorPos = copyLength;
		}
		// IEventReceiver callback
		if (swkbdInternalState->keyboardArg.receiverArg.IEventReceiver)
		{
			SwkbdIEventReceiver_t* eventReceiver = swkbdInternalState->keyboardArg.receiverArg.IEventReceiver.GetPtr();
			MPTR cbChangeString = eventReceiver->vTable->changeString.GetMPTR();
			if (cbChangeString)
			{
				changeStringParam_t* changeStringParam = _changeStringParam.GetPtr();
				changeStringParam->beginIndex = 0;
				changeStringParam->endIndex = 0;
				coreinitAsyncCallback_add(cbChangeString, 2, memory_getVirtualOffsetFromPointer(eventReceiver), _changeStringParam.GetMPTR());
			}
		}
	}
}

void swkbd_keyInput(uint32 keyCode)
{
	std::lock_guard lock(s_keyboardMutex);
	if (swkbdInternalState && swkbdInternalState->isActive)
		KeyInputLocked(keyCode);
}

static void KeyInputLocked(uint32 keyCode)
{
	if (swkbdInternalState->decideButtonWasPressed || (keyCode < 32 && keyCode != 8 && keyCode != 13))
		return;
	// Local editing takes ownership. A late GamePad reply must not overwrite it.
	StopGamePadKeyboard();
	if (keyCode == 8 || keyCode == 127) // backspace || backwards delete
	{
		if (swkbdInternalState->formStringLength > 0)
			swkbdInternalState->formStringLength--;
		swkbdInternalState->formStringBuffer[swkbdInternalState->formStringLength] = '\0';
		swkbd_inputStringChanged();
		return;
	}
	else if (keyCode == 13) // return
	{
		swkbd_finishInput();
		return;
	}
	// check if allowed character
	if ((keyCode >= 'a' && keyCode <= 'z') ||
		(keyCode >= 'A' && keyCode <= 'Z'))
	{
		// allowed
	}
	else if ((keyCode >= '0' && keyCode <= '9'))
	{
		// allowed
	}
	else if (keyCode == ' ' || keyCode == '.' || keyCode == '/' || keyCode == '?' || keyCode == '=')
	{
		// allowed
	}
	else if (keyCode < 32)
	{
		// control key
		return;
	}
	else
		;// return;
	// append character
	if (swkbdInternalState->formStringLength < swkbdInternalState->maxTextLength)
	{
		swkbdInternalState->formStringBuffer[swkbdInternalState->formStringLength] = keyCode;
		swkbdInternalState->formStringLength++;
		swkbdInternalState->formStringBuffer[swkbdInternalState->formStringLength] = '\0';
		swkbd_inputStringChanged();
	}
}

namespace swkbd
{
	class : public COSModule
	{
		public:
		std::string_view GetName() override
		{
			return "swkbd";
		}

		void RPLMapped() override
		{
			osLib_addFunction("swkbd", "SwkbdCreate__3RplFPUcQ3_2nn5swkbd10RegionTypeUiP8FSClient", swkbdExport_SwkbdCreate);
			osLib_addFunction("swkbd", "SwkbdGetStateKeyboard__3RplFv", swkbdExport_SwkbdGetStateKeyboard);
			osLib_addFunction("swkbd", "SwkbdGetStateInputForm__3RplFv", swkbdExport_SwkbdGetStateInputForm);
			osLib_addFunction("swkbd", "SwkbdSetReceiver__3RplFRCQ3_2nn5swkbd11ReceiverArg", swkbdExport_SwkbdSetReceiver);
			osLib_addFunction("swkbd", "SwkbdAppearInputForm__3RplFRCQ3_2nn5swkbd9AppearArg", swkbdExport_SwkbdAppearInputForm);
			osLib_addFunction("swkbd", "SwkbdDisappearInputForm__3RplFv", swkbdExport_SwkbdDisappearInputForm);
			osLib_addFunction("swkbd", "SwkbdDisappearKeyboard__3RplFv", swkbdExport_SwkbdDisappearKeyboard);
			osLib_addFunction("swkbd", "SwkbdAppearKeyboard__3RplFRCQ3_2nn5swkbd11KeyboardArg", swkbdExport_SwkbdAppearKeyboard);
			osLib_addFunction("swkbd", "SwkbdGetInputFormString__3RplFv", swkbdExport_SwkbdGetInputFormString);
			osLib_addFunction("swkbd", "SwkbdIsDecideOkButton__3RplFPb", swkbdExport_SwkbdIsDecideOkButton);
			osLib_addFunction("swkbd", "SwkbdInitLearnDic__3RplFPv", swkbdExport_SwkbdInitLearnDic);
			osLib_addFunction("swkbd", "SwkbdGetDrawStringInfo__3RplFPQ3_2nn5swkbd14DrawStringInfo", swkbdExport_SwkbdGetDrawStringInfo);
			osLib_addFunction("swkbd", "SwkbdIsNeedCalcSubThreadFont__3RplFv", swkbdExport_SwkbdIsNeedCalcSubThreadFont);
			osLib_addFunction("swkbd", "SwkbdIsNeedCalcSubThreadPredict__3RplFv", swkbdExport_SwkbdIsNeedCalcSubThreadPredict);
		};

		void rpl_entry(uint32 moduleHandle, coreinit::RplEntryReason reason) override
		{
			if (reason == coreinit::RplEntryReason::Loaded)
			{
				// todo
			}
			else if (reason == coreinit::RplEntryReason::Unloaded)
			{
				std::lock_guard lock(s_keyboardMutex);
				StopGamePadKeyboard();
				swkbdInternalState = nullptr;
			}
		}
	}s_COSswkbdModule;

	COSModule* GetModule()
	{
		return &s_COSswkbdModule;
	}
}
