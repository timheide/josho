# SD Card Component

This component provides a unified interface for SD card operations on the T-Dongle-S3 board.

## Features

- SD card initialization and mounting
- File and directory operations
- File browser HTML generation
- File size formatting
- Free space checking

## Card layout and mounting

`sd_card_init()` no longer mounts blindly. It runs three steps:

1. `sd_card_open()` – SDMMC host and card, raw sector access only
2. `sd_card_probe()` – reads the partition table (none / MBR incl. logical
   partitions / GPT) and detects the file system of every volume
   (FAT12/16/32, exFAT, NTFS, ext2/3/4, blank)
3. `sd_card_mount()` – mounts the first volume with a supported file system
   at `/sdcard`, through a diskio driver that only exposes that volume

Users that hand the raw card to someone else (USB MSC) call only
`sd_card_open()`/`sd_card_close()`.

Mountable:

| File system | Driver | Notes |
|---|---|---|
| FAT12/16/32 | ESP-IDF FatFs | |
| exFAT | FatFs (project `fatfs` override) | see `components/fatfs/README.tdongle.md` |
| ext2/3/4 | lwext4 (`components/lwext4`, **GPLv2**) | journal replay + journaling, read-only if unknown ro-compat features |
| NTFS | own driver (`components/ntfs`) | read/write; read-only if hibernated / fast-started by Windows; no compressed/encrypted files, see `components/ntfs/README.md` |

FAT/exFAT are registered through ESP-IDF's FAT VFS. All other drivers
implement `sd_fs_backend_t` (`sd_fs_backend.h`) and are exposed at the same
mount point by `sd_vfs.c`, so callers keep using open/read/opendir.
`sd_card_get_space()` and `sd_card_is_read_only()` work for every file
system. File names are UTF-8 everywhere (`CONFIG_FATFS_API_ENCODING_UTF_8`).

The detection code (`sd_card_probe.c`) has no ESP-IDF dependency and can be
compiled on a PC against disk images.

## Usage

### Basic Initialization

```c
#include "sd_card.h"

// Initialize SD card
esp_err_t ret = sd_card_init();
if (ret != ESP_OK) {
    ESP_LOGE(TAG, "Failed to initialize SD card");
    return ret;
}

// Check if SD card is mounted
if (sd_card_is_mounted()) {
    ESP_LOGI(TAG, "SD card is ready");
}
```

### File Operations

```c
// Open a file for reading
FILE* file = sd_card_open_file("/test.txt", "r");
if (file) {
    // Read from file
    char buffer[256];
    fgets(buffer, sizeof(buffer), file);
    sd_card_close_file(file);
}

// Delete a file
esp_err_t ret = sd_card_delete_file("/test.txt");
if (ret == ESP_OK) {
    ESP_LOGI(TAG, "File deleted successfully");
}
```

### Directory Operations

```c
// Create a directory
esp_err_t ret = sd_card_create_directory("/my_folder");
if (ret == ESP_OK) {
    ESP_LOGI(TAG, "Directory created");
}

// List files in directory (HTML format for web interface)
char* file_list = sd_card_list_files("/");
if (file_list) {
    // Use file_list in HTML response
    free(file_list);
}
```

### File Information

```c
// Get file info
sd_card_file_info_t file_info;
esp_err_t ret = sd_card_get_file_info("/test.txt", &file_info);
if (ret == ESP_OK) {
    ESP_LOGI(TAG, "File: %s, Size: %zu bytes", file_info.name, file_info.size);
}

// Get directory contents
sd_card_file_info_t* files;
int file_count;
ret = sd_card_get_directory_contents("/", &files, &file_count);
if (ret == ESP_OK) {
    for (int i = 0; i < file_count; i++) {
        ESP_LOGI(TAG, "File: %s", files[i].name);
    }
    free(files);
}
```

### Utility Functions

```c
// Format file size
char* size_str = sd_card_format_file_size(1024);
if (size_str) {
    ESP_LOGI(TAG, "Size: %s", size_str); // "1.0 KB"
    free(size_str);
}

// Get free space
size_t free_bytes, total_bytes;
esp_err_t ret = sd_card_get_free_space(&free_bytes, &total_bytes);
if (ret == ESP_OK) {
    ESP_LOGI(TAG, "Free: %zu bytes, Total: %zu bytes", free_bytes, total_bytes);
}
```

### Cleanup

```c
// Deinitialize SD card
sd_card_deinit();
```

## Configuration

The component is configured for the T-Dongle-S3 board with the following pin assignments:

- CLK: GPIO 12
- CMD: GPIO 16  
- D0: GPIO 14
- D1: GPIO 17
- D2: GPIO 21
- D3: GPIO 18

Mount point: `/sdcard`

## Dependencies

- `driver` - ESP-IDF driver framework
- `esp_vfs_fat` - FAT filesystem support

## Integration

To use this component in your project:

1. Add the component to your `CMakeLists.txt`:
```cmake
idf_component_register(
    SRCS "your_file.c"
    INCLUDE_DIRS "include"
    REQUIRES sd_card
)
```

2. Include the header in your source files:
```c
#include "sd_card.h"
```

3. Initialize the SD card in your application startup. 