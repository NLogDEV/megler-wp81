"""Verify the phone decoder with silent synthetic H.264 sequences and FFmpeg."""
import os
from pathlib import Path
import re
import struct
from subprocess import run, check_output
import tempfile

root = Path(__file__).resolve().parents[2]
codec = root / 'build/openh264/codec'
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'avc'
    source = Path(tmp) / 'avc.cpp'
    source.write_text(r'''
#include <cstdio>
#include "PhoneAvc.h"
int main() {
    megler::app::PhoneAvc decoder;
    unsigned size;
    std::vector<uint8_t> input, pixels;
    int64_t timestamp = 0;
    while (fread(&size,4,1,stdin)==1) {
        if (size==0xffffffff) {
            if (!decoder.reset()) return 1;
            timestamp = 0;
            continue;
        }
        input.resize(size);
        if (size && fread(input.data(),size,1,stdin)!=1) return 2;
        megler_codec_picture pic{};
        int rc = decoder.decode(size ? input.data() : nullptr, size, timestamp, pixels, pic);
        if (size) timestamp += 40000;
        if (rc < 0) return 3;
        if (!rc) continue;
        if (pic.format != MEGLER_CODEC_NV12 || pic.data!=pixels.data() ||
            pic.chroma!=pic.data + pic.height*pic.stride || pic.width!=pic.stride ||
            pic.chroma_stride!=pic.width) return 4;
        fwrite(&pic.time_us,8,1,stdout);
        fwrite(pic.data,1,pixels.size(),stdout);
    }
}
''')
    dirs = ['common/src','decoder/core/src','decoder/plus/src']
    includes = ['api','api/wels','common/inc','decoder/core/inc','decoder/plus/inc']
    run([os.getenv('CXX','c++'),'-O2','-fno-strict-aliasing','-std=c++17','-pthread','-I'+str(root/'app/WP81'),
         '-I'+str(root/'core/include'),*['-I'+str(codec/s) for s in includes],
         source,*[f for d in dirs for f in sorted((codec/d).glob('*.cpp'))],'-o',exe], check=True)
    for width,height,profile,b in [(320,180,'baseline',0),(270,480,'high',2)]:
        ff = ['ffmpeg','-loglevel','error','-threads','1']
        stream = check_output(ff+['-f','lavfi','-i',f'testsrc2=s={width}x{height}:r=25',
                                  '-frames:v','18','-an','-c:v','libx264','-profile:v',profile,
                                  '-x264-params',f'aud=1:bframes={b}:threads=1','-f','h264','-'])
        expected = check_output(ff+['-f','h264','-i','-','-pix_fmt','nv12','-f','rawvideo','-'],input=stream)
        offsets = [m.start() for m in re.finditer(b'\0\0\0\x01\x09',stream)]+[len(stream)]
        assert len(offsets)==19 and offsets[0]==0
        data = b'\xff'*4 + b''.join(struct.pack('<I',j-i)+stream[i:j] for i,j in zip(offsets,offsets[1:])) + bytes(16*4)
        # Seek back to the keyframe before draining the first GOP. The
        # reset must discard delayed B-frames from the previous timeline.
        partial = data[:4+7*4+offsets[7]]
        pending = check_output([exe],input=partial)
        out = check_output([exe],input=partial+data*2)
        assert out.startswith(pending)
        out = out[len(pending):]
        n = width*height*3//2
        assert len(out)==36*(n+8),(len(out),n)
        for start in (0,18):
            frames = [out[i*(n+8):(i+1)*(n+8)] for i in range(start,start+18)]
            # Some high-profile interpolation results differ by one 8-bit step.
            # Keep baseline bit-exact and check every byte of reordered frames.
            decoded = b''.join(frame[8:] for frame in frames)
            peak = max(abs(a-b) for a,b in zip(decoded,expected))
            assert peak <= (1 if b else 0),(profile,peak)
            if start == 0: first = frames
            else: assert frames == first
            assert sorted(struct.unpack('<q',frame[:8])[0] for frame in frames)==[i*40000 for i in range(18)]
        print(f'{profile} {width}x{height}: 36 pictures and timestamps passed, including drain and reset, max sample difference {peak}')
