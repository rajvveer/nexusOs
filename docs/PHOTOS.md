# Aurora Photos

Open a PNG, JPEG or uncompressed 24-bit or 32-bit BMP in Files. Photos reads the file signature, applies embedded JPEG orientation and shows transparent areas over a checkerboard. Zoom, rotation and panning affect the view only. The original files stay unchanged.

To open a guest file or browse a folder from Terminal, run `/bin/aurora-app photos /home/nexus/Pictures`. With no argument, Photos looks in the current user's Pictures directory or the home directory if Pictures is absent. If no image is available, choose **Browse Files** or press Enter.

| Action | Controls |
| --- | --- |
| Previous or next image | Left and Right arrows, Page Up and Page Down, or the toolbar arrows |
| First or last image | Home or End |
| Zoom in or out | Scroll the wheel, press + or −, or use the zoom buttons |
| Fit the window | F or 0 |
| Actual size at the current UI scale | 1 |
| Rotate clockwise or counterclockwise | R or Shift+R |
| Pan a zoomed image | Drag across the photo |
| Close | Escape |

The viewer lists up to 4,096 images in the same folder. It skips hidden siblings and symbolic links. It accepts individual files up to 64 MiB and images up to 24 million pixels with neither dimension exceeding 16,384 pixels. PNG and JPEG decoding use the GdkPixbuf library shipped with Aurora's browser runtime. BMP support is built in.

## Reproduce the guest checks

Run `python -I tests/test_aurora_photos.py` with Pillow, Zig, QEMU, a built NexusOS kernel and the unpacked browser runtime available. The test creates fresh FAT32 and ext4 images and runs the native decoder and renderer in each guest with networking off. It checks all three formats, JPEG orientation, transparency, clipping at 150% UI scale, navigation, zoom, rotation, panning and failure handling. It uses temporary images and leaves the installed desktop disk alone.
