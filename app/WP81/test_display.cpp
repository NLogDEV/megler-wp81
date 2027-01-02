// c++ -std=c++17 -O2 app/WP81/test_display.cpp -Icore/include -o /tmp/display && /tmp/display
#include "PhoneDisplay.h"
#include "PhoneText.h"
#include <cassert>
#include <cstdio>
#include <vector>
#include <random>
using namespace phone;

static void check(int w, int h, int pad, int turn) {
    int stride = w*4 + pad;
    std::vector<unsigned char> src(stride*h), dst(w*h*4);
    for (int i=0;i<w*h;++i)
        std::memcpy(src.data() + (i/w)*stride + 4*(i%w), &i, 4);
    copyFrame(dst.data(), src.data(), w, h, stride, turn);
    int pw = turn & 1 ? h : w, ph = turn & 1 ? w : h;
    for (int y=0; y<ph; ++y)
        for (int x=0; x<pw; ++x) {
            float u=(x+.5f)/pw, v=(y+.5f)/ph;
            guestPoint(turn,u,v);
            int pixel;
            std::memcpy(&pixel, dst.data()+4*(y*pw+x), 4);
            assert(pixel == int(v*h)*w + int(u*w));
            for (bool bottom : {false, true}) {
                const auto m = pictureMatrix(turn, float(w), float(h), bottom);
                float sx = pixel % w + .5f, sy = pixel / w + .5f;
                if (bottom) sy = h - sy;
                assert(sx*m.xx + sy*m.yx + m.x == x + .5f);
                assert(sx*m.xy + sy*m.yy + m.y == y + .5f);
            }
        }
}
static void changesTest() {
    std::vector<unsigned char> src, pending, front;
    std::mt19937 rng(24);
    FrameChanges history;
    size_t total=0, copied=0;
    for (int n=0;n<1200;++n) {
        int w=n%300<150?480:320, h=200, stride=w*4+13;
        src.resize(stride*h);
        pending.resize(w*h*4);
        if (!(n%107)) history={}; // intervening GPU frame or rotation
        int x=rng()%(w-32), y=rng()%(h-24);
        for (int i=y; i<y+24; ++i)
            std::memset(src.data()+i*stride+x*4,n,32*4);
        Damage change={x,y,32,24};
        if (!(n%53)) change={-1,0,5,5}; // fallback for invalid damage
        copied+=history.copy(pending.data(),src.data(),w,h,stride,change);
        total+=w*h*4;
        for (int i=0;i<h;++i)
            assert(!std::memcmp(src.data()+i*stride,pending.data()+i*w*4,w*4));
        if (rng()%3) {
            front.swap(pending);
            history.swapped();
        }
    }
    assert(copied<total/2);
    std::printf("1200 partial frames, %zu of %zu bytes copied\n",copied,total);
}

// Multiple partial updates can arrive before a display tick. At a window
// change, the first update after a hidden clear must replace every pixel.
// Exercise a padded source, including the first and last rows of a list.
static void retainedFrameTest() {
    std::mt19937 rng(28);
    for (int turn=0;turn<4;++turn) {
        const int w=turn&1?319:193, h=turn&1?193:319, stride=4*w+11;
        std::vector<unsigned char> src(stride*h), pending, front, ref(w*h*4);
        FrameChanges cpu;
        for (int n=0;n<600;++n) {
            bool newPage=n%23==0;
            if (newPage) std::fill(src.begin(),src.end(),n);
            for (int k=1+rng()%3;k;--k) {
                int x=rng()%(w-31),y=n%2?h-17:0;
                for (int i=y;i<y+17;++i)
                    std::memset(src.data()+i*stride+x*4,n+k,31*4);
                pending.resize(w*h*4);
                cpu.copy(pending.data(),src.data(),w,h,stride,
                         newPage?Damage{0,0,w,h}:Damage{x,y,31,17},turn);
                newPage=false;
            }
            front.swap(pending);
            cpu.swapped();
            copyFrame(ref.data(),src.data(),w,h,stride,turn);
            assert(front==ref);
        }
    }
    puts("2400 retained frames with page and edge changes passed");
}

static void inputTest() {
    assert(coveredPixels(24,640,1280) == 48);
    assert(coveredPixels(180,640,800) == 225);
    assert(!coveredPixels(180,0,800) && !coveredPixels(700,640,800));
    auto portrait = inputInsets(0,48,420);
    assert(portrait.top == 48 && portrait.keyboard == 420);
    assert(inputInsets(0,0,0).top == 0);
    assert(inputInsets(1,0,420).right == 420);
    assert(inputInsets(2,0,420).top == 420);
    assert(inputInsets(3,0,420).left == 420);
    auto checkEdit = [](std::wstring before, std::wstring after, unsigned erase, size_t start) {
        auto edit = changedTail(before, after);
        assert(edit.erase == erase && edit.start == start);
    };
    checkEdit(L" ", L"", 1, 0);
    checkEdit(L" ", L" text", 0, 1);
    checkEdit(L" ", L"text", 0, 0);
    checkEdit(L" old", L"new", 3, 0);
    checkEdit(L" hello", L" help", 2, 4);
    checkEdit(L" a", L" \u1eaf", 1, 1);
    // Test UTF-16 surrogate pairs even when the host has 32-bit wchar_t.
    std::wstring emoji = {L' ', wchar_t(0xd83d), wchar_t(0xde01)};
    checkEdit(emoji, L" ", 1, 1);
    checkEdit(emoji, {L' ', wchar_t(0xd83d), wchar_t(0xde03)}, 1, 1);
}

static void scalingTest() {
    FrameScaler scaler;
    std::mt19937 rng(26);
    for (int i = 0; i < 50; ++i) {
        int w = 17 + i % 3, h = 13 + i % 5;
        int width = i % 4 == 0 ? w : 27 - i % 16, height = 11 + i % 23;
        std::vector<unsigned char> src(w * h * 4);
        for (auto& byte : src) byte = (unsigned char)rng();
        auto dst = scaler.scale(src.data(), w, h, width, height);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                assert(!std::memcmp(dst + (y * width + x) * 4,
                    src.data() + (y * h / height * w + x * w / width) * 4, 4));
    }
    unsigned char pixel[4] = {};
    scaler.scale(pixel, 1, 1, 768, 1280);
    for (int i = 0; i < 59; ++i) assert(scaler.scale(pixel, 1, 1, 1, 1) == pixel);
    assert(!scaler.pixels.empty());
    assert(scaler.scale(pixel, 1, 1, 1, 1) == pixel && !scaler.pixels.capacity());
    assert(!scaler.columns.capacity());
}
int main() {
    scalingTest();
    inputTest();
    FrameCounts sample;
    sample.accepted(1);
    sample.accepted(4);
    sample.accepted(4); // overlay only
    assert(sample.submitted == 3 && sample.repeated == 1 && sample.replaced == 2);
    sample = {sample.last};
    sample.accepted(6);
    assert(sample.submitted == 1 && sample.replaced == 1);
    sample = {~0u};
    sample.accepted(0);
    assert(!sample.replaced && !sample.repeated);

    assert(androidDensity(480)==213 && androidDensity(720)==320);
    assert(androidDensity(768)==341 && androidDensity(1080)==480);
    const uint64_t mb = 1ull << 20;
    assert(presentDelay(1) == 1 && presentDelay(3) == 2);
    assert(presentDelay(8) == 4 && presentDelay(499) == 4);
    assert(!trimGraphics(false, 265*mb, 390*mb));
    assert(trimGraphics(false, 301*mb, 390*mb));
    assert(trimGraphics(1, 342*mb, 390*mb) == 2);
    assert(trimGraphics(2, 320*mb, 390*mb) == 2);
    assert(trimGraphics(2, 310*mb, 390*mb) == 2);
    assert(trimGraphics(2, 358*mb, 390*mb) == 3);
    // A feed can run here for minutes. Evict large photos while keeping
    // the small pages available again as soon as an OOM cooldown ends.
    assert(graphicsBudget(4).bitmaps == 0);
    assert(graphicsBudget(trimGraphics(4, 346*mb, 390*mb)).bitmaps == 2*mb);
    assert(graphicsBudget(3).textures == mb);
    for (unsigned level = 1; level <= 4; ++level) {
        assert(graphicsBudget(level).bitmaps < graphicsBudget(level-1).bitmaps);
        assert(graphicsBudget(level).textures < graphicsBudget(level-1).textures);
    }
    assert(trimGraphics(3, 321*mb, 390*mb) == 3);
    assert(trimGraphics(3, 319*mb, 390*mb) == 2);
    assert(trimGraphics(2, 290*mb, 390*mb) == 1);
    assert(trimGraphics(0, 995*mb, 1024*mb) == 3);
    assert(trimGraphics(2, 260*mb, 390*mb) == 0);
    assert(trimGraphics(true, 285*mb, 390*mb));
    assert(!trimGraphics(true, 260*mb, 390*mb));
    assert(!trimGraphics(false, 342*mb, 0));
    assert(!trimGraphics(false, 0, 390*mb));
    assert(!trimGraphics(false, 820*mb, 1024*mb));
    assert(trimGraphics(false, 970*mb, 1024*mb));
    retainedFrameTest();
    changesTest();
    for (int turn=0;turn<4;++turn) {
        assert(requestedTurn(MEGLER_ORIENTATION_LOCKED,turn)==turn);
        assert(requestedTurn(MEGLER_ORIENTATION_NOSENSOR,turn)==0);
        assert(requestedTurn(MEGLER_ORIENTATION_SENSOR_LANDSCAPE,turn)==1);
        assert(requestedTurn(MEGLER_ORIENTATION_PORTRAIT,turn)==0);
        assert(requestedTurn(MEGLER_ORIENTATION_REVERSE_PORTRAIT,turn)==2);
        assert(requestedTurn(MEGLER_ORIENTATION_REVERSE_LANDSCAPE,turn)==3);
        for (int pad : {0, 13}) {
            check(1,1,pad,turn);
            check(33,19,pad,turn);
            check(800,480,pad,turn);
            check(853,480,pad,turn);
        }
    }
    puts("All four display rotations and inverse touch mappings passed");
}
