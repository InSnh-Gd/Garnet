/*
 * Copyright 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include <stdlib.h>

typedef struct garnet_macos_window {
    NSWindow *window;
    NSView *view;
    CAMetalLayer *layer;
} garnet_macos_window;

garnet_macos_window *
garnet_macos_window_create(int width, int height)
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];

        NSRect rect = NSMakeRect(80, 80, width, height);
        NSWindow *window = [[NSWindow alloc]
            initWithContentRect:rect
                      styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        if (!window)
            return NULL;

        [window setTitle:@"Garnet OpenGL 4.6 Self-Test"];
        NSView *view = [window contentView];
        CAMetalLayer *layer = [CAMetalLayer layer];
        if (!layer) {
            [window release];
            return NULL;
        }
        layer.bounds = view.bounds;
        layer.contentsScale = window.backingScaleFactor > 0.0
            ? window.backingScaleFactor
            : 1.0;
        [view setLayer:layer];
        [view setWantsLayer:YES];
        [window orderFrontRegardless];

        garnet_macos_window *w = (garnet_macos_window *)calloc(1, sizeof(*w));
        if (!w) {
            [window close];
            [window release];
            return NULL;
        }
        w->window = window;
        w->view = [view retain];
        w->layer = [layer retain];
        return w;
    }
}

void *
garnet_macos_window_layer(garnet_macos_window *win)
{
    return win ? (void *)win->layer : NULL;
}

void
garnet_macos_window_pump(garnet_macos_window *win)
{
    (void)win;
    @autoreleasepool {
        NSEvent *ev = nil;
        while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                        untilDate:[NSDate distantPast]
                                           inMode:NSDefaultRunLoopMode
                                          dequeue:YES]) != nil) {
            [NSApp sendEvent:ev];
        }
        [NSApp updateWindows];
    }
}

void
garnet_macos_window_destroy(garnet_macos_window *win)
{
    if (!win)
        return;
    @autoreleasepool {
        [win->window orderOut:nil];
        [win->window close];
        [win->layer release];
        [win->view release];
        [win->window release];
        free(win);
    }
}
