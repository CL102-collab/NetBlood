#pragma once

#ifndef screenshot_h__
#define screenshot_h__

extern char screenshot_dir[BMAX_PATH];

int videoCaptureScreen(const char* filename, char inverseit) ATTRIBUTE((nonnull(1)));
int videoCaptureScreenTGA(const char* filename, char inverseit) ATTRIBUTE((nonnull(1)));

// Interactive PNG capture. Truecolor renderers complete it just before presenting.
void videoRequestScreenshot(const char* filename) ATTRIBUTE((nonnull(1)));
void videoCapturePendingScreenshot();

#endif // screenshot_h__
