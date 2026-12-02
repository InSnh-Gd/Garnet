"""The leaf classes of the GarnetAccel aux kext: one place, used by gen_gate.py (runtime gate table), gate_link.py (gates A/B) and layout_gate_host.py
(the host twin). (leaf, family parent, extra non-pure slots the leaf overrides itself, by demangled row-name prefix or absolute slot)."""
import os
# the non-pure slots GarnetFramebuffer overrides (see the leaf below); tests/host_test.cpp pins this list against the spec's table
FB_EXTRA = [184, 310, 311, 319, 322, 325, 326, 330, 331, 332, 344, 345]
FB_PURE = [309, 312, 313, 314, 315, 316, 317, 318]
LEAVES = [
    ('GarnetAccelerator',   'IOGraphicsAccelerator2',   [183, 184, 18, 322, 348, 329, 239, 238, 336]),   # IOService::probe, ::start, ::free, newSharedUserClient, newCommandQueue, newDisplayPipe, both newUserClient entries, newStatistics
    ('GarnetEventMachine',  'IOAccelEventMachineFast2', [35]),             # init (the hooked slots are added from TRAMP)
    ('GarnetTask',          'IOAccelTask',              []),
    ('GarnetDisplayMachine','IOAccelDisplayMachine',    []),               # inherits family start directly on IOPCIDevice
    ('GarnetSysMemory',     'IOAccelSysMemory',         []),
    ('GarnetMemoryMap',     'IOAccelMemoryMap',         []),
    ('GarnetVidMemory',     'IOAccelVidMemory',         []),
    ('GarnetResource',      'IOAccelResource2',         []),
    ('Garnet2DContext',     'IOAccel2DContext2',        []),
    ('GarnetSharedUserClient', 'IOAccelSharedUserClient2', []),
    ('GarnetCommandQueue',  'IOAccelCommandQueue',      []),
    ('GarnetDisplayPipe',   'IOAccelDisplayPipe',       [277]),            # aux 0.0.3: performTransaction, hand-written (its generated declaration is a placeholder)
    ('GarnetStatistics',    'IOAccelStatistics2',       [36]),             # ABI 5: writePerformanceStats, hand-written (its generated declaration is a placeholder)
    ('IOAccelGarnetSubmitter', 'IOAccelSubmitter2',     [18, 95, 184, 185, 266, 286, 292]), # ABI 6: free, serializeProperties, start, stop, externalMethod, clientClose, clientMemoryForType
    # aux 0.0.4 (M5, GarnetFramebuffer): the monitor B framebuffer. IOFramebuffer (IOGraphicsFamily, 350 slots, size 0x1d0, 8 pure: 309 and 312-318) is the SDK's class; the slots the leaf overrides besides
    # the OSDefine three and the pure ones: 184 start, 310 getVRAMRange, 311 enableController, 319 setDisplayMode, 322 getStartupDisplayMode, 325 / 326 set / getAttribute, 330 getConnectionCount, 331 / 332 set / getAttributeForConnection,
    # 344 hasDDCConnect, 345 getDDCBlock. Everything else (305 isConsoleDevice, 346-348 the interrupts, ...) is the family's own. The whole vtable (slots 0-349, so 305-348 included) is gated.
    ('GarnetFramebuffer',   'IOFramebuffer',            FB_EXTRA),
]
# Trampoline leaves (gates/gen_tramp.py): every listed slot is overridden by a generated function that first asks the ops table's generic vhook and otherwise takes its
# default. mode: 'zero' = 0/false/NULL (pure slots: there is no base), a number = that constant, 'base' = the family's own implementation (read from its vtable).
# An optional third element names the hook function the trampolines ask (default garnet_vhook, the ops table's generic vhook); the display pipe asks garnet_disp_vhook,
# which calls the ABI-2 disp_hook only while display is on (garnetaccel_pure.h disp_enabled) and otherwise reports "not handled" (-> the family's own slot).
# The extra column of LEAVES above is completed from here (a hooked slot is an override).
TRAMP = {
    'GarnetEventMachine':      ('GARNET_VC_EVENTMACHINE', {68: 'base', 72: 'zero', 73: 'zero', 84: 'zero', 85: 'zero', 86: '1', 87: 'zero'}),
    'GarnetSharedUserClient':  ('GARNET_VC_SHAREDUC',     {266: 'base'}),
    'GarnetCommandQueue':      ('GARNET_VC_CMDQUEUE',     {300: 'base', 301: 'base', 302: 'base', 303: 'base', 305: 'base', 316: 'base', 321: 'base', 326: 'base', 335: 'base', 336: 'base'}),
    'GarnetVidMemory':         ('GARNET_VC_VIDMEMORY',    {43: 'zero', 61: 'zero', 62: 'zero'}),
    'GarnetResource':          ('GARNET_VC_RESOURCE',     {58: 'zero', 60: 'zero', 61: 'zero', 62: 'zero', 63: 'zero', 64: 'zero', 65: 'zero'}),
    'Garnet2DContext':         ('GARNET_VC_CTX2D',        {360: 'zero', 361: 'zero'}),
    # aux 0.0.3: initFramebufferResource, isTransactionComplete, submitTransaction. Slot 277 (performTransaction) is declared by the generated header as the
    # placeholder _vslot277() (no paravirt descendant implements it, so gen_header.py has no signature for it): it is HAND-written (a naked tail jump).
    'GarnetDisplayPipe':       ('GARNET_VC_DISPLAYPIPE',  {267: 'base', 278: 'base', 279: 'base'}, 'garnet_disp_vhook'),
}
# slots overridden by hand in GarnetAccel.cpp (not generated), per tramp leaf
HAND = {'GarnetEventMachine': [35], 'GarnetDisplayPipe': [277]}

# The managed subclass count is fixed at 15; total vtable slots are summed dynamically from model.json
# via expected_slots(classes_map), with an optional GARNET_EXPECT_SLOTS override for pinned checks.
EXPECT_CLASSES = 15


def expected_slots(classes_map):
    """Return total expected vtable slots across LEAVES from model.json (or GARNET_EXPECT_SLOTS)."""
    override = os.environ.get('GARNET_EXPECT_SLOTS', '').strip()
    if override:
        val = int(override)
        if val <= 0:
            raise ValueError('GARNET_EXPECT_SLOTS must be a positive integer, got %r' % (override,))
        return val
    total = 0
    for _, parent, _ in LEAVES:
        if parent not in classes_map:
            raise ValueError('parent class %s missing from model.json' % parent)
        nslots = classes_map[parent].get('nslots')
        if not isinstance(nslots, int) or isinstance(nslots, bool) or nslots <= 0:
            raise ValueError('parent class %s has invalid nslots: %r' % (parent, nslots))
        total += nslots
    if total <= 0:
        raise ValueError('expected slot total must be positive')
    return total
# The negative controls of the host twin (layout_gate_host.py): for this class the twin re-runs the gate on corrupted copies of the tables and every one must FAIL.
NEGATIVE_CLASS = 'GarnetDisplayPipe'
FB_LEAF = 'GarnetFramebuffer'     # aux 0.0.4: the twin also runs negative controls over every slot 305..348 of this class

# slots every OSDefineMetaClassAndStructors class overrides: the two destructors and getMetaClass
OSDEFINE_SLOTS = [0, 1, 7]
