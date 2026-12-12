<p align="center">
  <img src="assets/lucas_wallpaper.png" width="120" alt="Lucas Wallpaper Logo" />
</p>

<h1 align="center">Lucas Wallpaper</h1>

<p align="center">
  <b>Phần mềm hình nền động <code>.mp4</code> siêu nhẹ, khởi động tức thì 0ms cho Windows 10 &amp; Windows 11</b><br/>
  Viết thuần bằng C++20, Win32 API, Direct3D 11, Direct2D và Windows Media Foundation — chỉ <b>1 file <code>LucasWallpaper.exe</code> duy nhất</b> (~945 KB).
</p>

<p align="center">
  <a href="https://github.com/lucasdeptraivodich/LucasWallpaper/releases/latest">
    <b>Tải ngay LucasWallpaper.exe (Releases)</b>
  </a>
</p>

---

## Điểm nổi bật

- **Chỉ 1 file duy nhất (`LucasWallpaper.exe`):** Tự chứa toàn bộ từ giao diện, bộ phát video phần cứng cho tới Windows Service, liên kết tĩnh `/MT` nên không cần cài thêm DLL, WebView2, Electron, FFmpeg hay `mpv`.
- **Khởi động 0ms cùng Windows:** Pre-warm GPU song song với `explorer.exe` ngay khi đăng nhập thay vì chờ mục `Startup` của Windows.
- **Nhẹ tối đa cho RAM & GPU:**
  - Bộ giải mã phần cứng `IMFMediaEngine` + D3D11 tái sử dụng duy nhất 1 `ID3D11Texture2D` render target.
  - Không tạo giao diện Direct2D khi chạy ngầm lúc khởi động; khi bấm `[X]` ẩn xuống khay hệ thống sẽ giải phóng toàn bộ bitmap/render target và xả working set RAM.
  - Tự động tạm dừng về **0% GPU** khi bạn chơi game / mở ứng dụng toàn màn hình, khi khóa máy (`Win + L`), hoặc khi rút sạc dùng pin (tùy chọn).
- **Hỗ trợ Video, Live Photo & Ảnh tĩnh:** Kéo-thả hoặc chọn `.mp4`, `.mov`, `.m4v`, Live Photo (`.heic`/`.jpg`/`.jpeg` kèm `.mov` trùng tên) hoặc ảnh tĩnh (`.png`, `.jpg`, `.heic`, `.webp`, `.bmp`, `.tif`) trong cùng 1 luồng — tự gắn nhãn **Ảnh động**, **Ảnh động · LIVE**, hoặc **Ảnh tĩnh** trên từng thẻ.
- **Đồng bộ cả Màn hình khóa (Lock Screen):** Tự động đặt khung hình đầu tiên (`00:00.000` / ảnh gốc) làm hình nền tĩnh Desktop lẫn **màn hình khóa Windows** (qua C++/WinRT `LockScreen::SetImageFileAsync` chạy nền không gây khựng UI).
- **Tương thích Windows 10 & Windows 11 (`24H2+`):** Hỗ trợ đầy đủ cả cơ chế `WorkerW` truyền thống lẫn cấu trúc desktop mới của Windows 11 `24H2`/`26H2`.
- **Giao diện Dark Mode trực quan:** Kéo-thả file `.mp4`/`.mov`/Live Photo, thư viện thumbnail đổi/xóa 1-click, thanh chỉnh âm lượng và khay hệ thống (System Tray).

---

## Cách hoạt động (Tại sao lại nhanh 0ms?)

Các phần mềm hình nền động thông thường hay gặp 1 trong 2 vấn đề:
1. **Chờ thư mục `Startup` của Windows:** Bị Windows trì hoãn 5–15 giây sau khi vào Desktop mới mở app, làm hiện màn hình tĩnh rất lâu.
2. **Tiêm DLL (`DLL Injection`) vào `explorer.exe`:** Dễ gây crash thanh Taskbar hoặc bị phần mềm diệt virus báo nhầm.

**Lucas Wallpaper giải quyết triệt để bằng kiến trúc 3 chế độ trong cùng 1 file `LucasWallpaper.exe`, hoàn toàn không đụng vào bộ nhớ của `explorer.exe`:**

```mermaid
flowchart LR
    A["1. Đăng nhập Windows"] -->|"WTS_SESSION_LOGON"| B["LucasWallpaper.exe --service (SYSTEM)"]
    B -->|"CreateProcessAsUserW + CreateEnvironmentBlock"| C["LucasWallpaper.exe --autostart"]
    C -->|"HIGH_PRIORITY_CLASS + Pre-warm VRAM"| D["D3D11 + IMFMediaEngine nạp sẵn Frame 0"]
    A -->|"Chạy song song"| E["explorer.exe tạo Progman / SHELLDLL_DefView"]
    D -->|"Dò mỗi 5ms + gửi 0x052C"| F["Gắn vào WorkerW sau icon Desktop"]
    E --> F
    F -->|"Unpause ngay lập tức"| G["Video chạy mượt tức thì (0ms chờ)"]
```

### Quy trình hoạt động chi tiết

1. **Tầng đánh thức sớm (`LucasWallpaper.exe --service`):**
   - Khi bạn bật công tắc **Tự bật cùng Windows**, Windows đăng ký dịch vụ `LucasWallpaperSvc` chạy ngầm ở chế độ tự động (`SERVICE_AUTO_START`).
   - Ngay mili-giây bạn vừa đăng nhập Windows (hoặc mở khóa màn hình), dịch vụ nhận sự kiện `WTS_SESSION_LOGON` và lập tức khởi chạy `LucasWallpaper.exe --autostart` vào đúng phiên làm việc người dùng (`winsta0\default`) với đầy đủ biến môi trường (`CreateEnvironmentBlock`) **cùng lúc với `explorer.exe`**.

2. **Tầng làm nóng GPU (`LucasWallpaper.exe --autostart`):**
   - Tiến trình tự nâng mức ưu tiên lên `HIGH_PRIORITY_CLASS`, khởi tạo Direct3D 11 (`ID3D11Multithread`), thiết lập tắt/mở âm lượng trước `SetSource` (tránh bị nổ tiếng) và nạp sẵn khung hình đầu tiên (`00:00.000`) vào bộ nhớ GPU ngay trong lúc Windows đang vẽ màn hình Desktop.
   - Đồng thời, mỗi khi bạn chọn hình nền mới, Lucas Wallpaper tự động tách khung hình `00:00.000` (hoặc giải mã ảnh tĩnh) ở độ phân giải gốc lưu vào `cached_first_frame.jpg` và đặt làm hình nền tĩnh của Windows (`SPI_SETDESKWALLPAPER`). Nhờ đó màn hình khóa → Desktop → hình nền chuyển tiếp mượt mà như một.

3. **Vòng lặp bám Desktop `5ms` (`WorkerW` Hook):**
   - Trong lúc chờ `explorer.exe` khởi tạo xong cửa sổ Desktop (`Progman` và `SHELLDLL_DefView`), Lucas Wallpaper kiểm tra mỗi `5ms`.
   - Ngay khi cửa sổ Desktop xuất hiện, Lucas Wallpaper gửi thông điệp `0x052C`, tìm đúng lớp `WorkerW` nằm **ngay phía sau icon Desktop** (xử lý được cả `WorkerW` độc lập của Win10 lẫn `WorkerW`/layered child trong `Progman` trên Win11 `24H2+`), gắn bề mặt Direct3D 11 vào và cho phát video/ảnh ngay lập tức.

4. **Tự động tiết kiệm tài nguyên:**
   - **Toàn màn hình / Chơi game:** Mỗi `500ms`, kiểm tra nếu có ứng dụng/game chạy toàn màn hình che kín màn hình chính → tạm dừng `IMFMediaEngine` và đưa luồng render vào trạng thái ngủ (`WaitForSingleObject`), giảm mức sử dụng GPU xuống **0%**.
   - **Dùng pin / Khóa máy:** Lắng nghe `WM_WTSSESSION_CHANGE` (`Win + L`) và `WM_POWERBROADCAST` để tạm dừng ngay lập tức khi khóa máy hoặc khi rút sạc (nếu bật *Pause on Battery*).
   - **Giao diện Dark-First Neutral & Song ngữ Việt / Anh:** Thiết kế 3 cột studio (`#121214` / `#1C1C1F` kết hợp hiệu ứng Windows 11 Mica), thanh tìm kiếm & bộ lọc nhanh (`Tất cả`, `Ảnh tĩnh`, `Ảnh động`, `4K`, `Siêu rộng`), cột **Preview Inspector** xem thông số (`Độ phân giải`, `FPS`, `Dung lượng`), chọn màn hình mục tiêu và tùy chọn **Monochrome Pro** hoặc **Dynamic Accent** tự trích xuất màu chủ đạo từ hình nền (hỗ trợ chuyển nhanh Tiếng Việt / English).

---

## Hướng dẫn sử dụng

1. Tải trực tiếp file **`LucasWallpaper.exe`** tại mục [**Releases**](https://github.com/lucasdeptraivodich/LucasWallpaper/releases/latest) (hoặc tự build từ mã nguồn bên dưới), sau đó đặt vào một thư mục cố định (ví dụ `C:\Tools\LucasWallpaper\LucasWallpaper.exe`).
2. Nhấp đúp mở **`LucasWallpaper.exe`**:
   - **Thêm hình nền:** Kéo-thả trực tiếp video / ảnh vào cửa sổ, hoặc bấm nút **+ Thêm hình nền**.
   - **Đổi / gán màn hình / xóa hình nền:** Bấm thẻ để áp dụng cho màn hình đang chọn (hoặc chuột phải vào thẻ để gán nhanh từng màn hình); rê chuột vào thẻ và bấm dấu **×** ở góc trên để xóa.
   - **Tự khởi động cùng Windows (0ms):** Bật công tắc **Tự bật cùng Windows** ở thanh dưới và bấm **Yes** ở hộp thoại quyền Admin (UAC).
   - **Các công tắc nhanh khác:**
     - **Tự dừng khi toàn màn hình:** Tự dừng khi chơi game / xem phim toàn màn hình (chọn phạm vi màn đang dùng hoặc mọi màn hình, kèm cửa sổ phóng to hay không).
     - **Tạm dừng khi dùng Pin:** Tự dừng khi rút sạc dùng pin laptop.
     - **Đồng bộ màn hình khóa:** Tự đồng bộ khung hình lên màn hình khóa Windows.
3. Bấm dấu **`[X]`** để ẩn cửa sổ xuống **System Tray** (khay đồng hồ góc dưới bên phải) trong khi hình nền vẫn chạy. Nhấp vào icon ở khay để mở lại, hoặc chuột phải → **Thoát Lucas Wallpaper** để thoát hẳn.

> **Nơi lưu dữ liệu người dùng:** Cấu hình và thư viện thumbnail (`320px`) được lưu tại `%LocalAppData%\LucasWallpaper\`.

---

## Tự biên dịch từ mã nguồn (Build)

**Yêu cầu:**
- Visual Studio 2022 (hoặc Build Tools 2022) với workload **Desktop development with C++** và Windows 10/11 SDK
- CMake `>= 3.20`

Mở PowerShell hoặc **x64 Native Tools Command Prompt for VS 2022** tại thư mục dự án và chạy:

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel
```

File thành phẩm độc lập sẽ được tạo tại: **`dist\LucasWallpaper.exe`**.

---

## Cấu trúc mã nguồn

```text
LucasWallpaper/
├── assets/
│   ├── lucas_wallpaper.ico       # Icon đa kích thước (16..256) nhúng vào EXE & Tray
│   └── lucas_wallpaper.png
├── src/
│   ├── app.rc                    # Resource script nhúng icon
│   ├── resource.h
│   ├── main.cpp                  # Điểm vào wWinMain (--service / --autostart / GUI), pre-warm & 5ms attach
│   ├── common/
│   │   ├── win_helpers.h         # RAII COM/BSTR/PROPVARIANT & hàm xả RAM
│   │   └── config_manager.h/.cpp # Đọc/ghi %LocalAppData%\LucasWallpaper\config.json
│   ├── service/
│   │   └── service_main.h/.cpp   # Windows Service LucasWallpaperSvc (Session 0 -> CreateProcessAsUserW)
│   ├── engine/
│   │   ├── desktop_hook.h/.cpp   # Tìm & gắn WorkerW (Win10 & Win11 24H2+), kiểm tra fullscreen/pin
│   │   ├── media_engine.h/.cpp   # Bộ phát D3D11 + IMFMediaEngine (1 render target tái sử dụng)
│   │   └── frame_extractor.h/.cpp# Tách frame 00:00.000 (gốc cho desktop, 320px cho thư viện)
│   └── ui/
│       ├── ui_tokens.h           # Hệ thống color token Dark-First Neutral, Dynamic Accent & từ điển Việt/Anh
│       ├── gui_window.h/.cpp     # Giao diện 3 cột Direct2D + Windows 11 Mica lazy-load & Preview Inspector
│       └── tray_icon.h/.cpp      # Biểu tượng & menu khay hệ thống (Việt / Anh)
└── CMakeLists.txt
```
