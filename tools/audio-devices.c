/* What Windows thinks of every sound output, for the AirPlay audio path.
 *
 *   gcc -O2 -o build/audio-devices.exe tools/audio-devices.c -lole32 -luuid
 *   build/audio-devices.exe
 *
 * One block per render endpoint: its name, its endpoint id, whether it is
 * enabled, whether it is muted and its volume. The default endpoint is marked,
 * so the reader can see what `airplay_audio = default` would open.
 */
#define UNICODE
#define _UNICODE
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#define INITGUID
#include <windows.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <stdio.h>
#include <string.h>

static void narrow(const wchar_t *wide, char *out, int cap) {
  if (!WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, cap, NULL, NULL) || cap < 1)
    snprintf(out, (size_t)cap, "?");
}

static const char *state_name(DWORD state) {
  switch (state) {
  case DEVICE_STATE_ACTIVE:
    return "active";
  case DEVICE_STATE_DISABLED:
    return "disabled";
  case DEVICE_STATE_NOTPRESENT:
    return "not-present";
  case DEVICE_STATE_UNPLUGGED:
    return "unplugged";
  default:
    return "unknown";
  }
}

/* `--unmute <part of the name>`: clears the mute of the first active output
 * whose name contains that text, and prints its state before and after. Used
 * when the monitor's HDMI output was muted and the receiver's tone reached a
 * muted endpoint. */
int main(int argc, char **argv) {
  const char *unmute = argc > 2 && !strcmp(argv[1], "--unmute") ? argv[2] : NULL;
  HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (FAILED(hr)) {
    printf("com failed: 0x%08lx\n", (unsigned long)hr);
    return 1;
  }
  IMMDeviceEnumerator *enumerator = NULL;
  hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                        &IID_IMMDeviceEnumerator, (void **)&enumerator);
  if (FAILED(hr) || !enumerator) {
    printf("no device enumerator: 0x%08lx\n", (unsigned long)hr);
    return 1;
  }

  char default_id[512] = "";
  IMMDevice *default_device = NULL;
  if (SUCCEEDED(enumerator->lpVtbl->GetDefaultAudioEndpoint(
          enumerator, eRender, eConsole, &default_device)) &&
      default_device) {
    LPWSTR id = NULL;
    if (SUCCEEDED(default_device->lpVtbl->GetId(default_device, &id)) && id) {
      narrow(id, default_id, sizeof default_id);
      CoTaskMemFree(id);
    }
    default_device->lpVtbl->Release(default_device);
  }

  IMMDeviceCollection *collection = NULL;
  hr = enumerator->lpVtbl->EnumAudioEndpoints(enumerator, eRender,
                                              DEVICE_STATEMASK_ALL, &collection);
  if (FAILED(hr) || !collection) {
    printf("no endpoints: 0x%08lx\n", (unsigned long)hr);
    return 1;
  }
  UINT count = 0;
  collection->lpVtbl->GetCount(collection, &count);
  printf("render endpoints: %u\n", count);
  for (UINT i = 0; i < count; i++) {
    IMMDevice *device = NULL;
    if (FAILED(collection->lpVtbl->Item(collection, i, &device)) || !device)
      continue;
    char name[256] = "?";
    char id[512] = "?";
    LPWSTR wide = NULL;
    IPropertyStore *properties = NULL;
    if (SUCCEEDED(device->lpVtbl->OpenPropertyStore(device, STGM_READ,
                                                    &properties)) &&
        properties) {
      PROPVARIANT value;
      PropVariantInit(&value);
      if (SUCCEEDED(properties->lpVtbl->GetValue(
              properties, &PKEY_Device_FriendlyName, &value)) &&
          value.vt == VT_LPWSTR)
        narrow(value.pwszVal, name, sizeof name);
      PropVariantClear(&value);
      properties->lpVtbl->Release(properties);
    }
    if (SUCCEEDED(device->lpVtbl->GetId(device, &wide)) && wide) {
      narrow(wide, id, sizeof id);
      CoTaskMemFree(wide);
    }
    DWORD state = 0;
    device->lpVtbl->GetState(device, &state);

    /* The volume and mute of the endpoint itself: what the owner's slider and
     * the mute key change, and what a tone would ride on. */
    char volume[96] = "volume=unreadable";
    IAudioEndpointVolume *control = NULL;
    if (SUCCEEDED(device->lpVtbl->Activate(device, &IID_IAudioEndpointVolume,
                                           CLSCTX_ALL, NULL,
                                           (void **)&control)) &&
        control) {
      float scalar = 0.0f;
      BOOL muted = FALSE;
      if (SUCCEEDED(control->lpVtbl->GetMasterVolumeLevelScalar(control,
                                                                &scalar)) &&
          SUCCEEDED(control->lpVtbl->GetMute(control, &muted)))
        snprintf(volume, sizeof volume, "volume=%.0f%% mute=%s",
                 scalar * 100.0f, muted ? "on" : "off");
      control->lpVtbl->Release(control);
    }

    printf("%s %s\n    id: %s\n    state: %s  %s\n",
           default_id[0] && strcmp(default_id, id) == 0 ? "*" : " ", name, id,
           state_name(state), volume);

    if (unmute && state == DEVICE_STATE_ACTIVE && strstr(name, unmute)) {
      IAudioEndpointVolume *control = NULL;
      if (SUCCEEDED(device->lpVtbl->Activate(device, &IID_IAudioEndpointVolume,
                                             CLSCTX_ALL, NULL,
                                             (void **)&control)) &&
          control) {
        HRESULT set = control->lpVtbl->SetMute(control, FALSE, NULL);
        float scalar = 0.0f;
        BOOL muted = TRUE;
        control->lpVtbl->GetMasterVolumeLevelScalar(control, &scalar);
        control->lpVtbl->GetMute(control, &muted);
        printf("    unmuted: hr=0x%08lx volume=%.0f%% mute=%s\n",
               (unsigned long)set, scalar * 100.0f, muted ? "on" : "off");
        control->lpVtbl->Release(control);
      }
      unmute = NULL;
    }
    device->lpVtbl->Release(device);
  }
  collection->lpVtbl->Release(collection);
  enumerator->lpVtbl->Release(enumerator);
  CoUninitialize();
  return 0;
}
