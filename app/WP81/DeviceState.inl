// Included in namespace phone. The Windows 10 headers omit these legacy
// Windows.Phone.Devices.Power interfaces. Keep the ABI in Windows.WinMD
// order, including only the methods used here.
struct __declspec(uuid("972adbdd-6720-4702-a476-b9d38a0070e3")) IPhoneBattery : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_RemainingChargePercent(INT32*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_RemainingDischargeTime(F::TimeSpan*) = 0;
};
struct __declspec(uuid("faf5bc70-6369-11e1-b86c-0800200c9a66")) IPhoneBatteryStatics : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetDefault(IPhoneBattery**) = 0;
};

struct DeviceState {
    ComPtr<IPhoneBattery> battery;
    ULONGLONG nextSample = 0;
    megler_battery last{};

    void start() {
        // Java caches its default time zone at startup. The Windows clock
        // already supplies UTC milliseconds, so never shift those here.
        ComPtr<IInspectable> calendar;
        ComPtr<W::Globalization::ITimeZoneOnCalendar> zone;
        HString name;
        if (SUCCEEDED(RoActivateInstance(HS(L"Windows.Globalization.Calendar"), &calendar)) &&
            calendar && SUCCEEDED(calendar.As(&zone)) &&
            SUCCEEDED(zone->GetTimeZone(name.GetAddressOf())) && name.Get()) {
            megler_set_timezone(utf8(name.GetRawBuffer(nullptr)).c_str());
        } else {
            logLine(1, "phone: calendar unavailable, using UTC", nullptr);
        }

        ComPtr<IPhoneBatteryStatics> factory;
        if (SUCCEEDED(RoGetActivationFactory(HS(L"Windows.Phone.Devices.Power.Battery"), IID_PPV_ARGS(&factory))) &&
            factory && SUCCEEDED(factory->GetDefault(&battery)) && battery) {
            sample();
        } else {
            logLine(1, "phone: battery unavailable, using the core default", nullptr);
        }
    }

    // The percentage event alone misses charger changes at a steady level.
    // Sample on entry, on resume and periodically while the guest is active.
    void sample() {
        nextSample = GetTickCount64() + 5000;
        if (!battery) return;
        INT32 percent = -1;
        if (FAILED(battery->get_RemainingChargePercent(&percent))) return;
        F::TimeSpan remaining{};
        if (FAILED(battery->get_RemainingDischargeTime(&remaining))) remaining.Duration = 0;
        megler_battery now{};
        if (!batteryReading(percent, remaining.Duration, now)) return;
        // A failed estimate is not an unplug event.
        if (now.status == 1 && last.present) {
            now.plugged = last.plugged;
            now.status = last.status;
        }
        if (last.present && last.level == now.level && last.status == now.status && last.plugged == now.plugged) return;
        megler_set_battery(&now);
        last = now;
        char message[96];
        std::snprintf(message, sizeof(message), "phone: battery %d%%, status %d, plugged %d", now.level, now.status, now.plugged);
        logLine(1, message, nullptr);
    }
};
