#ifndef GARNET_MACOS_WINDOW_H
#define GARNET_MACOS_WINDOW_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float yaw;
    float pitch;
    float distance;
    float split_x;     // [0..1] interactive A/B wipe divider
    int mode;          // 0, 1, 2 (keys '1', '2', '3')
    bool split_view;   // Space toggles A/B split view
    bool alt_view;     // 'w' toggles cluster/wireframe or error-heatmap view
    bool trigger_jump; // 'l' triggers dynamic light jump
    bool should_close;
    uint32_t width;
    uint32_t height;
} GDemoWindowState;

typedef struct GDemoWindow GDemoWindow;

#ifdef __cplusplus
extern "C" {
#endif

GDemoWindow *gdemo_window_create(const char *title, uint32_t width, uint32_t height);
void *gdemo_window_metal_layer(GDemoWindow *win); // Returns CAMetalLayer* (usable by Metal & VK_EXT_metal_surface)
bool gdemo_window_poll(GDemoWindow *win, GDemoWindowState *state);
void gdemo_window_set_title(GDemoWindow *win, const char *title);
void gdemo_window_destroy(GDemoWindow *win);

#ifdef __cplusplus
}
#endif

#if defined(__APPLE__) && defined(__OBJC__) && defined(GARNET_MACOS_WINDOW_IMPLEMENTATION)
#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>

@interface GarnetDemoView : NSView {
@public
    GDemoWindowState *demoState;
    NSPoint lastDrag;
    BOOL dragging;
}
@end

@implementation GarnetDemoView
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (CALayer *)makeBackingLayer {
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.contentsScale = NSScreen.mainScreen ? NSScreen.mainScreen.backingScaleFactor : 1.0;
    return layer;
}
- (void)mouseDown:(NSEvent *)event {
    dragging = YES;
    lastDrag = [self convertPoint:event.locationInWindow fromView:nil];
}
- (void)mouseUp:(NSEvent *)event { (void)event; dragging = NO; }
- (void)mouseDragged:(NSEvent *)event {
    if (!dragging || !demoState) return;
    NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
    float dx = (float)(p.x - lastDrag.x);
    float dy = (float)(p.y - lastDrag.y);
    lastDrag = p;
    if (event.modifierFlags & NSEventModifierFlagShift) {
        demoState->split_x += dx / (float)fmax(1.0, self.bounds.size.width);
        if (demoState->split_x < 0.05f) demoState->split_x = 0.05f;
        if (demoState->split_x > 0.95f) demoState->split_x = 0.95f;
    } else {
        demoState->yaw += dx * 0.008f;
        demoState->pitch += dy * 0.008f;
        if (demoState->pitch < -1.35f) demoState->pitch = -1.35f;
        if (demoState->pitch > 1.35f) demoState->pitch = 1.35f;
    }
}
- (void)scrollWheel:(NSEvent *)event {
    if (!demoState) return;
    demoState->distance *= (1.0f - (float)event.scrollingDeltaY * 0.02f);
    if (demoState->distance < 0.5f) demoState->distance = 0.5f;
    if (demoState->distance > 40.0f) demoState->distance = 40.0f;
}
- (void)keyDown:(NSEvent *)event {
    if (!demoState) return;
    NSString *chars = event.charactersIgnoringModifiers;
    if (chars.length == 0) return;
    unichar c = [chars characterAtIndex:0];
    if (c == 27 || c == 'q' || c == 'Q') demoState->should_close = true;
    else if (c == '1') { demoState->mode = 0; demoState->split_view = false; }
    else if (c == '2') { demoState->mode = 1; demoState->split_view = false; }
    else if (c == '3') { demoState->mode = 2; demoState->split_view = true; }
    else if (c == ' ') demoState->split_view = !demoState->split_view;
    else if (c == 'w' || c == 'W') demoState->alt_view = !demoState->alt_view;
    else if (c == 'l' || c == 'L') demoState->trigger_jump = true;
}
@end

@interface GarnetDemoWinDelegate : NSObject <NSWindowDelegate> {
@public
    GDemoWindowState *demoState;
}
@end

@implementation GarnetDemoWinDelegate
- (BOOL)windowShouldClose:(NSWindow *)sender {
    (void)sender;
    if (demoState) demoState->should_close = true;
    return YES;
}
- (void)windowDidResize:(NSNotification *)notification {
    NSWindow *w = notification.object;
    if (!demoState || !w) return;
    NSRect b = [w.contentView convertRectToBacking:w.contentView.bounds];
    demoState->width = (uint32_t)fmax(1.0, b.size.width);
    demoState->height = (uint32_t)fmax(1.0, b.size.height);
    CAMetalLayer *layer = (CAMetalLayer *)w.contentView.layer;
    if (layer) layer.drawableSize = b.size;
}
@end

struct GDemoWindow {
    NSWindow *window;
    GarnetDemoView *view;
    GarnetDemoWinDelegate *delegate;
    GDemoWindowState state;
};

GDemoWindow *gdemo_window_create(const char *title, uint32_t width, uint32_t height) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        GDemoWindow *w = (GDemoWindow *)calloc(1, sizeof(GDemoWindow));
        if (!w) return NULL;
        w->state.yaw = 0.6f;
        w->state.pitch = 0.35f;
        w->state.distance = 3.2f;
        w->state.split_x = 0.5f;
        w->state.width = width;
        w->state.height = height;

        NSRect rect = NSMakeRect(120, 120, width, height);
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable;
        w->window = [[NSWindow alloc] initWithContentRect:rect styleMask:style
                                                  backing:NSBackingStoreBuffered defer:NO];
        w->view = [[GarnetDemoView alloc] initWithFrame:rect];
        w->view.wantsLayer = YES;
        w->view->demoState = &w->state;
        w->delegate = [[GarnetDemoWinDelegate alloc] init];
        w->delegate->demoState = &w->state;

        w->window.contentView = w->view;
        w->window.delegate = w->delegate;
        w->window.title = title ? [NSString stringWithUTF8String:title] : @"Garnet Demo";
        [w->window makeFirstResponder:w->view];
        [w->window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];

        CAMetalLayer *layer = (CAMetalLayer *)w->view.layer;
        NSRect backing = [w->view convertRectToBacking:w->view.bounds];
        layer.drawableSize = backing.size;
        w->state.width = (uint32_t)fmax(1.0, backing.size.width);
        w->state.height = (uint32_t)fmax(1.0, backing.size.height);
        return w;
    }
}

void *gdemo_window_metal_layer(GDemoWindow *win) {
    if (!win || !win->view) return NULL;
    return (__bridge void *)win->view.layer;
}

bool gdemo_window_poll(GDemoWindow *win, GDemoWindowState *state) {
    if (!win) return false;
    @autoreleasepool {
        NSEvent *ev;
        while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                        untilDate:[NSDate distantPast]
                                           inMode:NSDefaultRunLoopMode
                                          dequeue:YES]) != nil) {
            [NSApp sendEvent:ev];
        }
        if (state) *state = win->state;
        win->state.trigger_jump = false;
        return !win->state.should_close;
    }
}

void gdemo_window_set_title(GDemoWindow *win, const char *title) {
    if (!win || !win->window || !title) return;
    @autoreleasepool {
        win->window.title = [NSString stringWithUTF8String:title];
    }
}

void gdemo_window_destroy(GDemoWindow *win) {
    if (!win) return;
    @autoreleasepool {
        [win->window close];
        win->window = nil;
        win->view = nil;
        win->delegate = nil;
        free(win);
    }
}
#elif defined(GARNET_MACOS_WINDOW_IMPLEMENTATION)
GDemoWindow *gdemo_window_create(const char *title, uint32_t width, uint32_t height) {
    (void)title; (void)width; (void)height;
    return NULL;
}
void *gdemo_window_metal_layer(GDemoWindow *win) { (void)win; return NULL; }
bool gdemo_window_poll(GDemoWindow *win, GDemoWindowState *state) { (void)win; (void)state; return false; }
void gdemo_window_set_title(GDemoWindow *win, const char *title) { (void)win; (void)title; }
void gdemo_window_destroy(GDemoWindow *win) { (void)win; }
#endif

#endif
