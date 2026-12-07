// PS4 link stubs for the Lime classes whose native backends are SDL-based.
// The PS4 backend feeds controller input through PS4Application::pollPad, so
// the clipboard, dialog, gamepad, joystick and touch surfaces only need to
// exist and stay inert. Compiled only for the ps4 target; the SDL sources are
// excluded with unless="ps4" in project/Build.xml.
#include <hx/CFFIPrime.h>
#include <system/Clipboard.h>
#include <ui/FileDialog.h>
#include <ui/Gamepad.h>
#include <ui/Joystick.h>
#include <ui/KeyCode.h>
#include <ui/Touch.h>

namespace lime
{

	char *Clipboard::GetText() { return nullptr; }
	bool Clipboard::HasText() { return false; }
	bool Clipboard::SetText(const char *) { return false; }

	bool Gamepad::Connect(int) { return false; }
	bool Gamepad::Disconnect(int) { return false; }
	int Gamepad::GetInstanceID(int) { return -1; }
	void Gamepad::AddMapping(const char *) {}
	char *Gamepad::GetDeviceGUID(int) { return nullptr; }
	const char *Gamepad::GetDeviceName(int) { return nullptr; }
	void Gamepad::Rumble(int, double, double, int) {}
	void Gamepad::SetLED(int, int, int, int) {}

	bool Joystick::Connect(int) { return false; }
	bool Joystick::Disconnect(int) { return false; }
	int Joystick::GetInstanceID(int) { return -1; }
	char *Joystick::GetDeviceGUID(int) { return nullptr; }
	const char *Joystick::GetDeviceName(int) { return nullptr; }
	int Joystick::GetNumAxes(int) { return 0; }
	int Joystick::GetNumButtons(int) { return 0; }
	int Joystick::GetNumHats(int) { return 0; }
	void Joystick::Rumble(int, double, double, int) {}
	void Joystick::SetLED(int, int, int, int) {}

	int32_t KeyCode::FromScanCode(int32_t keyCode) { return keyCode; }
	int32_t KeyCode::ToScanCode(int32_t keyCode) { return keyCode; }

	value Touch::GetDevices() { return alloc_null(); }
	const char *Touch::GetDeviceName(int) { return nullptr; }
	int Touch::GetDeviceType(int) { return 0; }

	void FileDialog::OpenDirectory(Window *, const char *, std::function<void(const char *const *, int, int)>, const char *, bool) {}
	void FileDialog::OpenFile(Window *, const char *, std::function<void(const char *const *, int, int)>, const char **, const char **, int, const char *, bool) {}
	void FileDialog::SaveFile(Window *, const char *, std::function<void(const char *const *, int, int)>, const char **, const char **, int, const char *) {}

} // namespace lime
