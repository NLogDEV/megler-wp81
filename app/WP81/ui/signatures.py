"""Keep generated API diagnostics in sync with the phone UI overlay."""


def remaining_stubs(data):
    def implemented(line):
        owner, name, desc = line.split()
        if owner == b'android/graphics/HardwareRenderer':
            return name in (b'setLightSourceGeometry', b'setLightSourceAlpha', b'createRenderRequest',
                            b'destroy', b'setSurface', b'start', b'stop', b'isDrawingEnabled', b'setDrawingEnabled')
        if owner == b'android/graphics/HardwareRenderer$FrameRenderRequest':
            return name in (b'setFrameCommitCallback', b'syncAndDraw')
        if owner == b'android/os/Message':
            return name in (b'isAsynchronous', b'setAsynchronous')
        if owner == b'android/os/MessageQueue':
            return name == b'isPolling'
        if owner == b'android/text/Layout':
            return name in (b'fillCharacterBounds', b'getLineRangeForDraw') or (name == b'drawText' and desc == b'(Landroid/graphics/Canvas;)V')
        if owner == b'android/text/BoringLayout':
            return name in (b'isBoring', b'make') or (name == b'replaceOrMake' and b';FF' not in desc)
        if owner in (b'android/graphics/Canvas', b'android/graphics/BaseRecordingCanvas'):
            return name == b'drawDoubleRoundRect' and b'[F' in desc
        # The pinned overlay already returns FIRSTSTRONG_LTR.
        return owner == b'android/widget/TextView' and name == b'getTextDirectionHeuristic'

    lines = data.splitlines(keepends=True)
    kept = [line for line in lines if not implemented(line)]
    if len(lines) - len(kept) != 24:
        raise ValueError('Review phone UI stubs')
    return b''.join(kept)
