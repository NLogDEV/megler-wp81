#include "PhoneSession.h"
#include <cassert>
#include <iostream>
using namespace phone;
int main(){
    Watchdog w;w.reset(100);
    w.check(30099,0,0,false);assert(!w.alert);
    w.check(30100,0,0,false);assert(w.alert);
    w.reset(30101);w.check(39000,0,0,false);assert(!w.alert);
    w.check(40000,1,1,false);w.check(200000,1,1,false);assert(!w.alert);
    w.input(200000,1);w.check(210000,1,2,false);assert(!w.alert);
    w.input(210001,2);w.input(217001,2);w.check(218001,1,2,false);assert(w.alert);
    w.check(219000,2,2,false);assert(!w.alert);
    w.input(220000,2);w.check(240000,2,2,true);w.check(260000,2,2,false);assert(!w.alert);
    w.check(260010,0,2,false);assert(w.alert);
    assert(bundleExtension(L".ApKs")&&bundleExtension(L".xapk")&&bundleExtension(L".APKM"));
    assert(!bundleExtension(L".xap")&&!bundleExtension(L".zip")&&!bundleExtension(L".apk"));
    assert(splitId(L"config.armeabi_v7a")&&splitId(L"chrome.config.en"));
    for(auto id:{L"",L"..",L"a/b",L"split.",L"a:b",L"dir\\file"})assert(!splitId(id));
    std::vector<ImportGroup> groups;
    groupImport(groups,L"config.en.apk",L"example.first");
    groupImport(groups,L"second.apk",L"example.second");
    groupImport(groups,L"third.xapk",L"");
    groupImport(groups,L"first.apk",L"example.first");
    groupImport(groups,L"fourth.apks",L"");
    assert(groups.size()==4&&groups[0].files.size()==2);
    assert(groups[0].files[1]==L"first.apk"&&groups[1].files.front()==L"second.apk");
    assert(groups[2].files.front()==L"third.xapk"&&groups[3].files.front()==L"fourth.apks");
    assert(tileKey(L"apk123")&&!tileKey(L"apk")&&!tileKey(L"apk../1"));
    assert(packageId(L"org.fdroid.fdroid")&&packageId(L"com.aurora.store"));
    for(auto n:{L"..",L"org.x/..",L"ab..cd",L"org.bad.",L"org.1foo",L"org.x:evil"})assert(!packageId(n));
    std::cout<<"Startup, idle, input timeout, recovery, pause, frame loss and identifier checks passed\n";
}
