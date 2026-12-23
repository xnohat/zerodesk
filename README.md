# zerodesk

Desktop nhẹ cho M5 CardputerZero: một window manager X11 viết bằng C, chạy các app Linux bình thường.

- **Màn LCD 320x170**: mỗi app full màn trên màn ảo từ 640x340, tự nới khi hộp thoại to hơn.
- **Màn ngoài (HDMI)**: cửa sổ nổi có thanh tiêu đề, taskbar, đồng hồ.

| Phím | Việc |
|---|---|
| Alt+A | Danh sách app, gõ để tìm |
| Alt+J | Cửa sổ kế tiếp (bàn phím USB: Alt+Tab cũng được) |
| Alt+Tab | Về launcher, ZeroDesk tạm dừng |
| Fn + phím âm lượng / độ sáng | Chỉnh âm lượng, tắt tiếng, độ sáng LCD |
| Alt+W | Đóng cửa sổ |
| Alt+X | Thu vừa màn / 1:1 (LCD) |
| Alt+R | Vẽ lại màn hình, dò lại màn ngoài |
| Alt+M | Bật/tắt chế độ chuột |
| Alt+Z / Alt+K | Bật tiếng Việt / đổi Telex, VNI (vnimed) |
| Fn+H (hoặc Alt+G) | Bảng phím |
| Alt+E | Thoát desktop (bấm lần nữa để ép thoát) |

Chế độ chuột (Alt+M) chỉ dùng lớp Fn nên vẫn gõ chữ bình thường: Fn+F/Z/X/C di chuyển (giữ lâu thì
nhanh dần), Fn+Enter click trái (giữ = click phải), Fn+Space để cầm rồi Fn+Space lần nữa để thả (Esc huỷ), Fn+L/M cuộn. Chạm Fn hai lần để khoá Fn.

Lớp Fn của bàn phím: H bảng phím, J chụp màn hình (vào ~/Pictures), A/S/D tắt tiếng, âm lượng, U/I độ sáng,
Q/W/E nhạc, F/Z/X/C mũi tên, K/N Home/End, L/M PgUp/PgDn, Backspace = Delete, B = Insert, số = F1-F10, O/P = F11/F12.

Trên màn ngoài: kéo thanh tiêu đề để di chuyển, kéo cạnh/góc để đổi cỡ, double-click để phóng to,
Alt+kéo trái/phải để di chuyển/đổi cỡ từ bất kỳ đâu.

Build: `make`, `make deb`. Test ngoài màn hình: `tools/xvfb.sh small 640x340` hoặc `tools/xvfb.sh pc 1280x720`.
Gói cần `xserver-xorg-legacy` (Xorg setuid) vì launcher chạy bằng user thường.
Log: `$XDG_RUNTIME_DIR/zerodesk.log`, `/var/log/Xorg.*.log`.
