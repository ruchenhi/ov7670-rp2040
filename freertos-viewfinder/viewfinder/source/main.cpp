#include <windows.h>
#include <commdlg.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

template <typename T> class ComPtr {
 public:
  ~ComPtr() { reset(); }
  T* get() const { return p_; }
  T* operator->() const { return p_; }
  T** put() { reset(); return &p_; }
  void reset() { if (p_) p_->Release(); p_ = nullptr; }
  ComPtr() = default;
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;
 private:
  T* p_ = nullptr;
};

struct Device { std::wstring name, link; };
struct Frame { UINT32 width = 0, height = 0; std::vector<uint8_t> pixels; };

static HWND g_window, g_devices, g_status, g_refresh, g_start, g_stop, g_save;
static std::vector<Device> g_device_list;
static std::thread g_worker;
static std::atomic<bool> g_stop_requested{false}, g_frame_pending{false};
static std::mutex g_mutex;
static Frame g_frame;
static std::wstring g_worker_message;
static IMFMediaSource* g_source = nullptr; // guarded by g_mutex; non-owning
static constexpr UINT WM_FRAME_READY = WM_APP + 1;
static constexpr UINT WM_CAPTURE_STATUS = WM_APP + 2;
static constexpr UINT WM_CAPTURE_STOPPED = WM_APP + 3;
static constexpr UINT WM_INITIAL_ENUMERATE = WM_APP + 4;
enum { ID_DEVICES=100, ID_REFRESH, ID_START, ID_STOP, ID_SAVE };

static void status_from_worker(const std::wstring& message) {
  { std::lock_guard<std::mutex> lock(g_mutex); g_worker_message = message; }
  PostMessageW(g_window, WM_CAPTURE_STATUS, 0, 0);
}

static std::wstring hr_message(const wchar_t* text, HRESULT hr) {
  wchar_t buf[64];
  swprintf(buf, sizeof(buf)/sizeof(buf[0]), L" (0x%08lX)", static_cast<unsigned long>(hr));
  return std::wstring(text) + buf;
}

static HRESULT enumerate_devices(std::vector<Device>& devices) {
  devices.clear();
  ComPtr<IMFAttributes> attrs;
  IMFActivate** list = nullptr;
  UINT32 count = 0;
  HRESULT hr = MFCreateAttributes(attrs.put(), 1);
  if (SUCCEEDED(hr)) hr = attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                                           MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
  if (SUCCEEDED(hr)) hr = MFEnumDeviceSources(attrs.get(), &list, &count);
  if (FAILED(hr)) return hr;
  for (UINT32 i = 0; i < count; ++i) {
    WCHAR *name = nullptr, *link = nullptr;
    UINT32 name_len = 0, link_len = 0;
    HRESULT h1 = list[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &name_len);
    HRESULT h2 = list[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &link_len);
    if (SUCCEEDED(h1) && SUCCEEDED(h2)) devices.push_back({name, link});
    CoTaskMemFree(name);
    CoTaskMemFree(link);
    list[i]->Release();
  }
  CoTaskMemFree(list);
  return S_OK;
}

static HRESULT open_device(const std::wstring& selected, IMFMediaSource** source) {
  *source = nullptr;
  ComPtr<IMFAttributes> attrs;
  IMFActivate** list = nullptr;
  UINT32 count = 0;
  HRESULT hr = MFCreateAttributes(attrs.put(), 1);
  if (SUCCEEDED(hr)) hr = attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                                          MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
  if (SUCCEEDED(hr)) hr = MFEnumDeviceSources(attrs.get(), &list, &count);
  if (FAILED(hr)) return hr;
  hr = MF_E_NOT_FOUND;
  for (UINT32 i = 0; i < count; ++i) {
    WCHAR* link = nullptr;
    UINT32 n = 0;
    if (SUCCEEDED(list[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &n)) &&
        selected == link && !*source)
      hr = list[i]->ActivateObject(IID_PPV_ARGS(source));
    CoTaskMemFree(link);
    list[i]->Release();
  }
  CoTaskMemFree(list);
  return hr;
}

static HRESULT copy_sample(IMFSample* sample, UINT32 width, UINT32 height, LONG default_stride, Frame& out) {
  ComPtr<IMFMediaBuffer> buffer;
  HRESULT hr = sample->ConvertToContiguousBuffer(buffer.put());
  if (FAILED(hr)) return hr;
  const size_t row_bytes = static_cast<size_t>(width) * 4u;
  out.width = width; out.height = height;
  out.pixels.resize(row_bytes * height);
  ComPtr<IMF2DBuffer> buf2d;
  if (SUCCEEDED(buffer->QueryInterface(IID_PPV_ARGS(buf2d.put())))) {
    BYTE* scan = nullptr;
    LONG pitch = 0;
    hr = buf2d->Lock2D(&scan, &pitch);
    if (FAILED(hr)) return hr;
    if (!scan || pitch == 0 || static_cast<uint64_t>(pitch < 0 ? -static_cast<int64_t>(pitch) : pitch) < row_bytes) {
      buf2d->Unlock2D(); return E_FAIL;
    }
    for (UINT32 y=0; y<height; ++y)
      std::memcpy(out.pixels.data()+static_cast<size_t>(y)*row_bytes, scan+static_cast<ptrdiff_t>(y)*pitch, row_bytes);
    buf2d->Unlock2D();
    return S_OK;
  }
  BYTE* data = nullptr;
  DWORD max_len = 0, current_len = 0;
  hr = buffer->Lock(&data, &max_len, &current_len);
  if (FAILED(hr)) return hr;
  int64_t pitch = default_stride;
  size_t abs_pitch = static_cast<size_t>(pitch < 0 ? -pitch : pitch);
  if (!data || abs_pitch < row_bytes || static_cast<uint64_t>(abs_pitch) * height > current_len) {
    buffer->Unlock(); return E_FAIL;
  }
  const BYTE* first = pitch < 0 ? data + abs_pitch*(height-1) : data;
  for (UINT32 y=0; y<height; ++y)
    std::memcpy(out.pixels.data()+static_cast<size_t>(y)*row_bytes, first+static_cast<ptrdiff_t>(y)*pitch, row_bytes);
  buffer->Unlock();
  return S_OK;
}

static void capture_thread(std::wstring selected) {
  HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(hr)) { status_from_worker(hr_message(L"COM initialization failed", hr)); PostMessageW(g_window, WM_CAPTURE_STOPPED, 0, 0); return; }
  {
    ComPtr<IMFMediaSource> source;
    ComPtr<IMFSourceReader> reader;
    ComPtr<IMFAttributes> attrs;
    ComPtr<IMFMediaType> output;
    UINT32 width=0, height=0;
    LONG stride=0;
    bool published_source = false;
    hr = open_device(selected, source.put());
    if (SUCCEEDED(hr)) {
      std::lock_guard<std::mutex> lock(g_mutex);
      g_source = source.get();
      published_source = true;
    }
    if (SUCCEEDED(hr) && g_stop_requested) hr = E_ABORT;
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(attrs.put(), 1);
    if (SUCCEEDED(hr)) hr = attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromMediaSource(source.get(), attrs.get(), reader.put());
    if (SUCCEEDED(hr)) {
      // Require the RP2040 firmware's advertised 160x120 YUY2 mode.
      bool found = false;
      HRESULT select_hr = MF_E_INVALIDMEDIATYPE;
      for (DWORD i=0;;++i) {
        ComPtr<IMFMediaType> native;
        HRESULT nh = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, native.put());
        if (nh == MF_E_NO_MORE_TYPES) break;
        if (FAILED(nh)) break;
        GUID subtype = GUID_NULL; UINT32 w=0,h=0;
        if (SUCCEEDED(native->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_YUY2 &&
            SUCCEEDED(MFGetAttributeSize(native.get(), MF_MT_FRAME_SIZE, &w, &h)) && w==160 && h==120) {
          found = true;
          select_hr=reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, native.get());
          if (SUCCEEDED(select_hr)) break;
        }
      }
      if (!found || FAILED(select_hr)) hr=select_hr;
    }
    if (SUCCEEDED(hr)) {
      ComPtr<IMFMediaType> native;
      hr = reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, native.put());
      if (SUCCEEDED(hr)) hr = MFGetAttributeSize(native.get(), MF_MT_FRAME_SIZE, &width, &height);
      GUID subtype=GUID_NULL;
      if (SUCCEEDED(hr) && (FAILED(native->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
                            subtype != MFVideoFormat_YUY2 || width != 160 || height != 120)) hr=MF_E_INVALIDMEDIATYPE;
    }
    if (SUCCEEDED(hr) && (width == 0 || height == 0 || width > 4096 || height > 2160)) hr = E_FAIL;
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(output.put());
    if (SUCCEEDED(hr)) hr = output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(output.get(), MF_MT_FRAME_SIZE, width, height);
    if (SUCCEEDED(hr)) hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, output.get());
    if (SUCCEEDED(hr)) {
      ComPtr<IMFMediaType> actual;
      hr = reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, actual.put());
      if (SUCCEEDED(hr)) hr = MFGetAttributeSize(actual.get(), MF_MT_FRAME_SIZE, &width, &height);
      if (SUCCEEDED(hr) && (width == 0 || height == 0 || width > 4096 || height > 2160)) hr = E_FAIL;
      UINT32 raw_stride=0;
      if (SUCCEEDED(hr) && SUCCEEDED(actual->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride))) stride=static_cast<LONG>(raw_stride);
      else if (SUCCEEDED(hr)) stride=-static_cast<LONG>(width*4);
      GUID subtype=GUID_NULL;
      if (SUCCEEDED(hr) && (FAILED(actual->GetGUID(MF_MT_SUBTYPE, &subtype)) || subtype != MFVideoFormat_RGB32)) hr=E_FAIL;
    }
    if (SUCCEEDED(hr)) {
      wchar_t msg[160];
      swprintf(msg, 160, L"Preview: %lu x %lu; source YUY2, display RGB32.", (unsigned long)width, (unsigned long)height);
      status_from_worker(msg);
    }
    while (SUCCEEDED(hr) && !g_stop_requested) {
      DWORD flags=0, stream=0;
      LONGLONG timestamp=0;
      ComPtr<IMFSample> sample;
      hr=reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &stream, &flags, &timestamp, sample.put());
      if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))) {
        if (SUCCEEDED(hr)) hr=E_FAIL;
        break;
      }
      if (!sample.get()) continue;
      Frame frame;
      hr=copy_sample(sample.get(), width, height, stride, frame);
      if (FAILED(hr)) break;
      { std::lock_guard<std::mutex> lock(g_mutex); g_frame=std::move(frame); }
      if (!g_frame_pending.exchange(true)) PostMessageW(g_window, WM_FRAME_READY, 0, 0);
    }
    if (FAILED(hr) && hr != E_ABORT && !g_stop_requested)
      status_from_worker(hr_message(L"Camera error: select a device supporting YUY2 160x120; check USB", hr));
    if (published_source) {
      std::lock_guard<std::mutex> lock(g_mutex);
      g_source = nullptr;
    }
    if (source.get()) source->Shutdown();
  }
  CoUninitialize();
  PostMessageW(g_window, WM_CAPTURE_STOPPED, 0, 0);
}

static void stop_capture() {
  g_stop_requested = true;
  IMFMediaSource* source = nullptr;
  { std::lock_guard<std::mutex> lock(g_mutex); source=g_source; if (source) source->AddRef(); }
  if (source) { source->Shutdown(); source->Release(); }
  if (g_worker.joinable()) g_worker.join();
}

static void refresh_devices() {
  HRESULT hr=enumerate_devices(g_device_list);
  SendMessageW(g_devices, CB_RESETCONTENT, 0, 0);
  if (FAILED(hr)) { SetWindowTextW(g_status, hr_message(L"Could not enumerate cameras", hr).c_str()); return; }
  for (const auto& d : g_device_list) SendMessageW(g_devices, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(d.name.c_str()));
  if (g_device_list.empty()) SetWindowTextW(g_status, L"No camera found. Connect the RP2040, then press Refresh.");
  else SetWindowTextW(g_status, L"Select the RP2040 camera (often TinyUSB Device), then press Start.");
  // Do not select a camera automatically.
}

static void write_photo(HWND hwnd) {
  Frame frame;
  { std::lock_guard<std::mutex> lock(g_mutex); frame=g_frame; }
  if (frame.pixels.empty()) { MessageBoxW(hwnd, L"No frame is available yet.", L"Save photo", MB_OK|MB_ICONINFORMATION); return; }
  wchar_t filename[MAX_PATH]=L"photo.bmp";
  OPENFILENAMEW dialog{}; dialog.lStructSize=sizeof(dialog); dialog.hwndOwner=hwnd;
  dialog.lpstrFilter=L"Bitmap image (*.bmp)\0*.bmp\0\0"; dialog.lpstrFile=filename;
  dialog.nMaxFile=MAX_PATH; dialog.lpstrDefExt=L"bmp"; dialog.Flags=OFN_OVERWRITEPROMPT|OFN_PATHMUSTEXIST;
  if (!GetSaveFileNameW(&dialog)) return;
  BITMAPFILEHEADER file{}; BITMAPINFOHEADER info{};
  file.bfType=0x4D42; file.bfOffBits=sizeof(file)+sizeof(info);
  file.bfSize=file.bfOffBits+static_cast<DWORD>(frame.pixels.size());
  info.biSize=sizeof(info); info.biWidth=static_cast<LONG>(frame.width); info.biHeight=-static_cast<LONG>(frame.height);
  info.biPlanes=1; info.biBitCount=32; info.biCompression=BI_RGB; info.biSizeImage=static_cast<DWORD>(frame.pixels.size());
  HANDLE h=CreateFileW(filename, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h==INVALID_HANDLE_VALUE) { MessageBoxW(hwnd, L"Cannot create the file.", L"Save failed", MB_OK|MB_ICONERROR); return; }
  DWORD written=0;
  bool ok=WriteFile(h,&file,sizeof(file),&written,nullptr) && written==sizeof(file);
  ok=ok && WriteFile(h,&info,sizeof(info),&written,nullptr) && written==sizeof(info);
  ok=ok && WriteFile(h,frame.pixels.data(),static_cast<DWORD>(frame.pixels.size()),&written,nullptr) && written==frame.pixels.size();
  CloseHandle(h);
  if (!ok) { DeleteFileW(filename); MessageBoxW(hwnd, L"Could not write the complete image.", L"Save failed", MB_OK|MB_ICONERROR); }
  else SetWindowTextW(g_status, L"Photo saved as BMP.");
}

static void layout(HWND hwnd) {
  RECT c; GetClientRect(hwnd,&c); int w=c.right;
  MoveWindow(g_devices,10,10,std::max(180,w-410),250,TRUE);
  int x=std::max(200,w-400);
  MoveWindow(g_refresh,x,10,85,28,TRUE); MoveWindow(g_start,x+90,10,85,28,TRUE);
  MoveWindow(g_stop,x+180,10,85,28,TRUE); MoveWindow(g_save,x+270,10,120,28,TRUE);
  MoveWindow(g_status,10,45,std::max(100,w-20),38,TRUE);
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
  case WM_CREATE:
    g_window=hwnd;
    g_devices=CreateWindowW(L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST|WS_VSCROLL,0,0,0,0,hwnd,(HMENU)ID_DEVICES,nullptr,nullptr);
    g_refresh=CreateWindowW(L"BUTTON",L"Refresh",WS_CHILD|WS_VISIBLE,0,0,0,0,hwnd,(HMENU)ID_REFRESH,nullptr,nullptr);
    g_start=CreateWindowW(L"BUTTON",L"Start",WS_CHILD|WS_VISIBLE,0,0,0,0,hwnd,(HMENU)ID_START,nullptr,nullptr);
    g_stop=CreateWindowW(L"BUTTON",L"Stop",WS_CHILD|WS_VISIBLE,0,0,0,0,hwnd,(HMENU)ID_STOP,nullptr,nullptr);
    g_save=CreateWindowW(L"BUTTON",L"Save photo",WS_CHILD|WS_VISIBLE,0,0,0,0,hwnd,(HMENU)ID_SAVE,nullptr,nullptr);
    g_status=CreateWindowW(L"STATIC",L"",WS_CHILD|WS_VISIBLE,0,0,0,0,hwnd,nullptr,nullptr,nullptr);
    layout(hwnd); SetWindowTextW(g_status,L"Looking for video devices...");
    PostMessageW(hwnd,WM_INITIAL_ENUMERATE,0,0); return 0;
  case WM_SIZE: layout(hwnd); InvalidateRect(hwnd,nullptr,TRUE); return 0;
  case WM_COMMAND:
    switch (LOWORD(wp)) {
    case ID_REFRESH: stop_capture(); refresh_devices(); break;
    case ID_START: {
      LRESULT index=SendMessageW(g_devices,CB_GETCURSEL,0,0);
      if (index==CB_ERR || static_cast<size_t>(index)>=g_device_list.size()) { MessageBoxW(hwnd,L"Select a camera first.",L"Viewfinder",MB_OK|MB_ICONINFORMATION); break; }
      stop_capture();
      { std::lock_guard<std::mutex> lock(g_mutex); g_frame=Frame{}; }
      g_stop_requested=false; g_frame_pending=false;
      SetWindowTextW(g_status,L"Opening selected camera...");
      g_worker=std::thread(capture_thread,g_device_list[static_cast<size_t>(index)].link);
      break;
    }
    case ID_STOP: stop_capture(); SetWindowTextW(g_status,L"Camera stopped."); break;
    case ID_SAVE: write_photo(hwnd); break;
    }
    return 0;
  case WM_FRAME_READY: g_frame_pending=false; InvalidateRect(hwnd,nullptr,FALSE); return 0;
  case WM_INITIAL_ENUMERATE: refresh_devices(); return 0;
  case WM_CAPTURE_STATUS: { std::lock_guard<std::mutex> lock(g_mutex); SetWindowTextW(g_status,g_worker_message.c_str()); return 0; }
  case WM_CAPTURE_STOPPED: return 0;
  case WM_PAINT: {
    PAINTSTRUCT ps; HDC dc=BeginPaint(hwnd,&ps); RECT rect; GetClientRect(hwnd,&rect);
    rect.top=90; FillRect(dc,&rect,(HBRUSH)GetStockObject(BLACK_BRUSH));
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_frame.pixels.empty() && rect.bottom>rect.top) {
      int available_w=rect.right-rect.left, available_h=rect.bottom-rect.top;
      int dw=available_w, dh=static_cast<int>(static_cast<int64_t>(dw)*g_frame.height/g_frame.width);
      if (dh>available_h) { dh=available_h; dw=static_cast<int>(static_cast<int64_t>(dh)*g_frame.width/g_frame.height); }
      BITMAPINFO info{}; info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER); info.bmiHeader.biWidth=static_cast<LONG>(g_frame.width);
      info.bmiHeader.biHeight=-static_cast<LONG>(g_frame.height); info.bmiHeader.biPlanes=1; info.bmiHeader.biBitCount=32; info.bmiHeader.biCompression=BI_RGB;
      SetStretchBltMode(dc,COLORONCOLOR);
      StretchDIBits(dc,(available_w-dw)/2,rect.top+(available_h-dh)/2,dw,dh,0,0,g_frame.width,g_frame.height,g_frame.pixels.data(),&info,DIB_RGB_COLORS,SRCCOPY);
    }
    EndPaint(hwnd,&ps); return 0;
  }
  case WM_GETMINMAXINFO: reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize={650,300}; return 0;
  case WM_DESTROY: stop_capture(); PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(hwnd,msg,wp,lp);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
  HRESULT hr=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
  if (FAILED(hr)) { MessageBoxW(nullptr,L"COM initialization failed.",L"Viewfinder",MB_OK|MB_ICONERROR); return 1; }
  hr=MFStartup(MF_VERSION);
  if (FAILED(hr)) { MessageBoxW(nullptr,L"Media Foundation is unavailable. Install the Windows Media Feature Pack if required.",L"Viewfinder",MB_OK|MB_ICONERROR); CoUninitialize(); return 1; }
  WNDCLASSW wc{}; wc.lpfnWndProc=window_proc; wc.hInstance=instance; wc.lpszClassName=L"RP2040CameraViewfinder";
  wc.hCursor=LoadCursorW(nullptr,IDC_ARROW); wc.hbrBackground=(HBRUSH)(COLOR_WINDOW+1);
  RegisterClassW(&wc);
  HWND hwnd=CreateWindowW(wc.lpszClassName,L"RP2040 OV7670 Viewfinder",WS_OVERLAPPEDWINDOW,CW_USEDEFAULT,CW_USEDEFAULT,860,650,nullptr,nullptr,instance,nullptr);
  if (!hwnd) { MFShutdown(); CoUninitialize(); return 1; }
  ShowWindow(hwnd,show); UpdateWindow(hwnd);
  MSG msg; while (GetMessageW(&msg,nullptr,0,0)>0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
  stop_capture(); MFShutdown(); CoUninitialize(); return 0;
}
