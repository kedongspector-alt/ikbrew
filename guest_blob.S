// SPDX-License-Identifier: GPL-3.0-or-later
// Carries the built guest inside the app binary, so the sideload signer never
// sees it as a second Mach-O. The app writes it out to a file and loads that.
.section __DATA,__const
.globl _guest_blob
.globl _guest_blob_end
.p2align 3
_guest_blob:
    .incbin "guest.macho"
_guest_blob_end:

.globl _hello_blob
.globl _hello_blob_end
.p2align 3
_hello_blob:
    .incbin "hello.macho"
_hello_blob_end:

.globl _app_blob
.globl _app_blob_end
.p2align 3
_app_blob:
    .incbin "app.macho"
_app_blob_end:

.globl _gfx_blob
.globl _gfx_blob_end
.p2align 3
_gfx_blob:
    .incbin "gfx.macho"
_gfx_blob_end:

.globl _parent_blob
.globl _parent_blob_end
.p2align 3
_parent_blob:
    .incbin "parent.macho"
_parent_blob_end:

.globl _child_blob
.globl _child_blob_end
.p2align 3
_child_blob:
    .incbin "child.macho"
_child_blob_end:

.globl _notify_blob
.globl _notify_blob_end
.p2align 3
_notify_blob:
    .incbin "notify.macho"
_notify_blob_end:

.globl _metal_blob
.globl _metal_blob_end
.p2align 3
_metal_blob:
    .incbin "metal.macho"
_metal_blob_end:

.globl _prefs_blob
.globl _prefs_blob_end
.p2align 3
_prefs_blob:
    .incbin "prefs.macho"
_prefs_blob_end:

.globl _screen_blob
.globl _screen_blob_end
.p2align 3
_screen_blob:
    .incbin "screen.macho"
_screen_blob_end:

.globl _layer_blob
.globl _layer_blob_end
.p2align 3
_layer_blob:
    .incbin "layer.macho"
_layer_blob_end:
