# xfiler – trình quản lý tệp 2 ngăn siêu nhẹ cho Windows

C++17 + **Win32 API thuần** (không MFC / Qt / .NET / iostream). Một file nguồn `xfiler.cpp`.

## 1. Bố cục

```
┌──────────────┬───────────────────────┬───────────────────────┐
│ Cây thư mục  │ [C: ▾] [C:\Users     ] │ [D: ▾] [D:\Data      ] │
│  This PC     │ Name   Size  Modified  │ Name   Size  Modified  │
│  ├ C:\       │ ..                     │ ..                     │
│  │ ├ Users   │ Docs   <DIR>           │ Backup <DIR>           │
│  └ D:\       │ a.txt  1 KB            │ b.iso  4 GB            │
├──────────────┴───────────────────────┴───────────────────────┤
│ [A] 12 folders, 40 files | selected: 3 (1.2 MB) | free: 120 GB│
└──────────────────────────────────────────────────────────────┘
```

- **Cửa sổ 1 – cây thư mục** (`SysTreeView32`): đồng bộ theo ngăn đang active; bấm vào cây = điều hướng ngăn active.
- **Cửa sổ 2 & 3 – hai ngăn tệp**: mỗi ngăn có combobox chọn ổ đĩa (nhớ thư mục cuối của từng ổ), ô nhập đường dẫn, danh sách tệp. Ngăn đang active có ô đường dẫn tô xanh.
- Kéo 2 thanh chia (splitter) để đổi độ rộng; cài đặt lưu vào `xfiler.ini` cạnh file exe (kích thước, vị trí, thư mục, kiểu sắp xếp, hiện file ẩn).

## 2. Chức năng

| Nhóm | Chức năng |
|---|---|
| Điều hướng | Enter / double-click mở; Backspace lên cấp trên (tự chọn lại thư mục vừa rời); gõ chữ để nhảy tới tệp; nhập đường dẫn (hỗ trợ `%ENV%`); Tab đổi ngăn |
| Sao chép / di chuyển | F5 copy, F6 move sang ngăn kia; **kéo thả giữa 2 ngăn / vào cây** (Ctrl = copy, Shift = move, mặc định cùng ổ = move, khác ổ = copy); Ctrl+C/X/V tương thích clipboard của Explorer |
| Quản lý | F2 đổi tên tại chỗ, F7 thư mục mới, tạo file text mới, F8 / Del xoá vào Thùng rác, Shift+Del xoá hẳn, Properties (Alt+Enter) |
| Chọn | Ctrl+A chọn tất cả, Ctrl+I đảo chọn |
| Tiện ích | Ctrl+U hoán đổi 2 ngăn, Ctrl+M nhân đôi thư mục sang ngăn kia, mở Command Prompt tại đây, Show in Explorer, copy đường dẫn / tên |
| Hiển thị | Sắp xếp theo Tên / Size / Ngày (click tiêu đề; thư mục luôn đứng trước; tên sắp xếp tự nhiên `file2 < file10`), Ctrl+H hiện file ẩn, Ctrl+R làm mới |
| Tự cập nhật | Theo dõi thay đổi thư mục (không polling), tự refresh và **giữ nguyên vùng chọn** |
| Chuột phải | Menu nhẹ riêng của xfiler (trên tệp / trên vùng trống). Mục "Windows menu…" hoặc **Shift + chuột phải** mở menu shell đầy đủ của Windows (Send To, 7-Zip, Git… – chỉ nạp khi bạn gọi) |

## 3. Vì sao nhẹ & nhanh

| Kỹ thuật | Tác dụng |
|---|---|
| **ListView ảo** (`LVS_OWNERDATA`) | Control không lưu item nào; thư mục 500.000 tệp chỉ tốn ~16 MB dữ liệu + tên, vẽ tức thì |
| `Entry` 32 byte + **một pool tên chung** | Không cấp phát `std::wstring` cho từng tệp, ít phân mảnh heap |
| Icon nạp lười, chỉ cho hàng đang hiển thị | `SHGetFileInfo + USEFILEATTRIBUTES` – không chạm đĩa; dùng chung System Image List |
| `FindFirstFileExW(FindExInfoBasic, LARGE_FETCH)` | Đường liệt kê nhanh nhất, bỏ qua tên 8.3 |
| Cây thư mục **nạp lười**, đường dẫn tính từ cây (không lưu chuỗi) | Chỉ nạp khi mở nhánh, **giải phóng khi thu gọn** |
| Vòng lặp `MsgWaitForMultipleObjectsEx` + `FindFirstChangeNotification` | 0% CPU khi rảnh, không timer định kỳ, refresh được gom (debounce 250 ms) |
| Thu nhỏ working set khi minimize / 5 s sau khi thao tác | RAM hiển thị trong Task Manager thấp |
| Không CRT nặng: link tĩnh, `-fno-exceptions -fno-rtti`, `-Os`, `--gc-sections` | exe nhỏ (khoảng vài trăm KB), khởi động tức thì |
| Thao tác tệp qua `SHFileOperation` | Có hộp thoại tiến trình, Thùng rác, undo của Windows |

## 4. Biên dịch

Cần Windows 10+.

**MinGW-w64**
```bat
windres xfiler.rc -O coff -o xfiler_res.o
g++ -std=c++17 -Os -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections ^
    -municode -mwindows -static -s -Wl,--gc-sections xfiler.cpp xfiler_res.o -o xfiler.exe ^
    -lcomctl32 -lshlwapi -lshell32 -lole32 -luuid -luxtheme -lgdi32 -luser32
```

**MSVC** (Developer Command Prompt): chạy `build.bat`.

> Lưu ý: mã được viết và rà soát kỹ nhưng **chưa được biên dịch/chạy thử** trong môi trường tạo ra nó (không có toolchain Windows). Nếu trình biên dịch báo lỗi nhỏ (thiếu include, khác phiên bản header), hãy gửi lại thông báo lỗi để mình sửa.

## 5. Giới hạn hiện tại / hướng mở rộng

- Giao diện tiếng Anh (chuỗi nằm tập trung trong `BuildMenu`, `CtxMenu`, `IDM_ABOUT` – dễ dịch).
- Chưa hỗ trợ đường dẫn dài >260 ký tự cho thao tác tệp (SHFileOperation); duyệt thư mục thì được.
- Chưa có: tìm kiếm, lịch sử Back/Forward, tab, xem trước, nén/giải nén, so sánh/đồng bộ thư mục, chế độ tối.
- Ý tưởng tiếp theo: ghép `ReadDirectoryChangesW` để phát hiện thay đổi chính xác hơn, chỉ mục tìm kiếm dựa trên MFT/USN Journal, cache icon theo phần mở rộng, thao tác tệp chạy nền (thread) kèm hàng đợi.
