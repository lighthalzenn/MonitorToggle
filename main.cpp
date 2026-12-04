// MonitorToggle: Ctrl+Alt+Shift+Q로 모든 모니터 전원과 기본 재생 장치 음소거를 함께 토글한다.
//
// 끄기는 두 겹이다.
// 1. DDC/CI로 모니터마다 VCP 0xD6(전원 모드)=4를 보낸다. 5(완전 끔)는 모니터가 DDC까지 꺼서 다시 켤 수 없다.
// 2. SC_MONITORPOWER로 그래픽카드 출력 신호를 끊는다. 가운데 모니터(한성 TFG32Q14PQ)는 신호가 있으면
//    DDC 끄기 뒤 1~2초 만에 스스로 켜지고, 입력을 바꿔도 5초 만에 DP로 돌아오므로 신호를 끊어야만 꺼진 채로 있다.
// Windows는 입력이 들어오면 출력을 다시 켜므로, 꺼짐 상태에서 화면 켜짐 알림(GUID_CONSOLE_DISPLAY_STATE)을 받으면 즉시 다시 끊는다.
// 신호 끊기는 HWND_BROADCAST로 보내지 않는다. 다른 프로그램 창들이 뒤늦게 처리해 켠 뒤에 다시 꺼질 수 있어서
// 자기 창에만 보내고, 처리 시점에 아직 꺼짐 상태인지 확인한다.
// 바탕화면 구성은 건드리지 않으므로 창이 옮겨지지 않는다.
#include <windows.h>
#include <physicalmonitorenumerationapi.h>
#include <lowlevelmonitorconfigurationapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <wrl/client.h>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
	constexpr int		kHotkeyId		= 1;
	constexpr BYTE		kVcpPowerMode	= 0xD6;
	constexpr DWORD		kPowerOn		= 1;
	constexpr DWORD		kPowerOff		= 4;
	constexpr wchar_t	kWindowClass[]	= L"MonitorToggleWindow";
	constexpr UINT		kMsgCutSignal	= WM_APP + 1;
	constexpr DWORD		kDdcOnDelayMs	= 1000;	// 신호가 돌아온 뒤 DDC 켜기를 보낼 때까지

	struct OffState
	{
		std::vector<PHYSICAL_MONITOR>	monitors;	// 끌 때 얻은 핸들을 켤 때 그대로 쓴다
		ComPtr<IAudioEndpointVolume>	volume;		// 끌 때의 기본 재생 장치
		BOOL							wasMuted = FALSE;
		bool							off = false;
	};

	OffState	gState;
	HWND		gWindow = nullptr;

	BOOL CALLBACK collectMonitors(_In_ HMONITOR hMonitor, _In_opt_ HDC, _In_opt_ LPRECT, _In_ LPARAM lParam)
	{
		auto* list = reinterpret_cast<std::vector<PHYSICAL_MONITOR>*>(lParam);
		DWORD count = 0;
		if ( FALSE == GetNumberOfPhysicalMonitorsFromHMONITOR(hMonitor, &count) || 0 == count )
			return(TRUE);

		std::vector<PHYSICAL_MONITOR> monitors(count);
		if ( FALSE != GetPhysicalMonitorsFromHMONITOR(hMonitor, count, monitors.data()) )
			list->insert(list->end(), monitors.begin(), monitors.end());
		return(TRUE);
	}

	ComPtr<IAudioEndpointVolume> getDefaultEndpointVolume(void)
	{
		ComPtr<IMMDeviceEnumerator> enumerator;
		ComPtr<IMMDevice> device;
		ComPtr<IAudioEndpointVolume> volume;
		if ( FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) )
			return(nullptr);
		if ( FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) )
			return(nullptr);
		if ( FAILED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(volume.GetAddressOf()))) )
			return(nullptr);
		return(volume);
	}

	void cutSignal(void)
	{
		PostMessageW(gWindow, kMsgCutSignal, 0, 0);
	}

	// SC_MONITORPOWER로 다시 켜는 값(-1)은 최근 Windows에서 듣지 않아 마우스를 1픽셀 갔다 오게 한다
	void restoreSignal(void)
	{
		INPUT inputs[2] = {};
		inputs[0].type = INPUT_MOUSE;
		inputs[0].mi.dx = 1;
		inputs[0].mi.dwFlags = MOUSEEVENTF_MOVE;
		inputs[1] = inputs[0];
		inputs[1].mi.dx = -1;
		SendInput(2, inputs, sizeof(INPUT));
	}

	void turnOff(_Inout_ OffState& state)
	{
		EnumDisplayMonitors(nullptr, nullptr, collectMonitors, reinterpret_cast<LPARAM>(&state.monitors));
		for ( PHYSICAL_MONITOR& monitor : state.monitors )
			SetVCPFeature(monitor.hPhysicalMonitor, kVcpPowerMode, kPowerOff);

		state.volume = getDefaultEndpointVolume();
		if ( nullptr != state.volume )
		{
			state.volume->GetMute(&state.wasMuted);
			state.volume->SetMute(TRUE, nullptr);
		}

		state.off = true;
		cutSignal();
	}

	void turnOn(_Inout_ OffState& state)
	{
		// 먼저 꺼짐 상태를 풀어야 화면 켜짐 알림에 다시 끊지 않는다
		state.off = false;
		restoreSignal();
		Sleep(kDdcOnDelayMs);

		for ( PHYSICAL_MONITOR& monitor : state.monitors )
			SetVCPFeature(monitor.hPhysicalMonitor, kVcpPowerMode, kPowerOn);
		if ( false == state.monitors.empty() )
			DestroyPhysicalMonitors(static_cast<DWORD>(state.monitors.size()), state.monitors.data());
		state.monitors.clear();

		// 끄기 전에 이미 음소거였다면 그대로 둔다
		if ( nullptr != state.volume && FALSE == state.wasMuted )
			state.volume->SetMute(FALSE, nullptr);
		state.volume.Reset();
	}

	LRESULT CALLBACK windowProc(_In_ HWND hWnd, _In_ UINT message, _In_ WPARAM wParam, _In_ LPARAM lParam)
	{
		switch ( message )
		{
		case WM_HOTKEY:
			if ( kHotkeyId == wParam )
			{
				if ( gState.off )
					turnOn(gState);
				else
					turnOff(gState);
			}
			return(0);

		case kMsgCutSignal:
			if ( gState.off )
				DefWindowProcW(hWnd, WM_SYSCOMMAND, SC_MONITORPOWER, 2);
			return(0);

		case WM_POWERBROADCAST:
			if ( PBT_POWERSETTINGCHANGE == wParam && gState.off )
			{
				auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
				// Data: 0 꺼짐, 1 켜짐, 2 흐림
				if ( GUID_CONSOLE_DISPLAY_STATE == setting->PowerSetting && sizeof(DWORD) == setting->DataLength && 0 != *reinterpret_cast<const DWORD*>(setting->Data) )
					cutSignal();
			}
			return(TRUE);
		}
		return(DefWindowProcW(hWnd, message, wParam, lParam));
	}
}

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int)
{
	if ( FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) )
		return(1);

	// 화면 켜짐 알림을 받으려고 보이지 않는 창을 하나 만든다
	WNDCLASSEXW windowClass = {};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.lpfnWndProc = windowProc;
	windowClass.hInstance = hInstance;
	windowClass.lpszClassName = kWindowClass;
	RegisterClassExW(&windowClass);
	HWND hWnd = CreateWindowExW(0, kWindowClass, L"MonitorToggle", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);
	gWindow = hWnd;

	if ( nullptr == hWnd || FALSE == RegisterHotKey(hWnd, kHotkeyId, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, 'Q') )
	{
		MessageBoxW(nullptr, L"Ctrl+Alt+Shift+Q를 등록하지 못했습니다.\n이미 실행 중이거나 다른 프로그램이 쓰고 있습니다.", L"MonitorToggle", MB_ICONERROR);
		CoUninitialize();
		return(1);
	}
	HPOWERNOTIFY powerNotify = RegisterPowerSettingNotification(hWnd, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);

	MSG msg;
	while ( 0 < GetMessageW(&msg, nullptr, 0, 0) )
		DispatchMessageW(&msg);

	if ( gState.off )
		turnOn(gState);

	if ( nullptr != powerNotify )
		UnregisterPowerSettingNotification(powerNotify);
	UnregisterHotKey(hWnd, kHotkeyId);
	DestroyWindow(hWnd);
	CoUninitialize();
	return(0);
}
