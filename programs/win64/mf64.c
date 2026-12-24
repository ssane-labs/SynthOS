/* Media Foundation's objects, which Steam's video decoder builds without checking for errors */
#include <initguid.h>
#include <stdio.h>
#include <windows.h>
#define COBJMACROS
#include <mfapi.h>
#include <mfidl.h>

#define FN(type, name)                                                        \
    typedef type;                                                             \
    name##_fn name = (name##_fn)(void *)GetProcAddress(mf, #name)

int main(void)
{
    HMODULE mf = LoadLibraryA("mfplat.dll");
    if (!mf) {
        printf("mf64 no mfplat.dll\n");
        return 1;
    }
    FN(HRESULT(WINAPI *MFCreateAttributes_fn)(IMFAttributes **, UINT32), MFCreateAttributes);
    FN(HRESULT(WINAPI *MFCreateMediaType_fn)(IMFMediaType **), MFCreateMediaType);
    FN(HRESULT(WINAPI *MFCreateStreamDescriptor_fn)(DWORD, DWORD, IMFMediaType **, IMFStreamDescriptor **),
       MFCreateStreamDescriptor);
    FN(HRESULT(WINAPI *MFCreateSample_fn)(IMFSample **), MFCreateSample);
    FN(HRESULT(WINAPI *MFCreateMemoryBuffer_fn)(DWORD, IMFMediaBuffer **), MFCreateMemoryBuffer);
    FN(HRESULT(WINAPI *MFCreateEventQueue_fn)(IMFMediaEventQueue **), MFCreateEventQueue);

    IMFAttributes *a = NULL, *b = NULL;
    MFCreateAttributes(&a, 4);
    MFCreateAttributes(&b, 4);
    if (!a || !b) {
        printf("mf64 no attribute store\n");
        return 1;
    }
    UINT32 u = 0, chars = 0, size = 0;
    UINT64 q = 0;
    double d = 0;
    GUID g = {0};
    WCHAR text[16] = {0};
    BYTE blob[4] = {0};
    IMFAttributes_SetUINT32(a, &MF_MT_AVG_BITRATE, 7);
    IMFAttributes_SetUINT64(a, &MF_MT_FRAME_SIZE, 0x100000002ull);
    IMFAttributes_SetDouble(a, &MF_MT_FRAME_RATE, 2.5);
    IMFAttributes_SetGUID(a, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFAttributes_SetString(a, &MF_MT_AM_FORMAT_TYPE, L"name");
    IMFAttributes_SetBlob(a, &MF_MT_USER_DATA, (const UINT8 *)"abcd", 4);
    IMFAttributes_GetUINT32(a, &MF_MT_AVG_BITRATE, &u);
    IMFAttributes_GetUINT64(a, &MF_MT_FRAME_SIZE, &q);
    IMFAttributes_GetDouble(a, &MF_MT_FRAME_RATE, &d);
    IMFAttributes_GetGUID(a, &MF_MT_MAJOR_TYPE, &g);
    IMFAttributes_GetString(a, &MF_MT_AM_FORMAT_TYPE, text, 16, &chars);
    IMFAttributes_GetBlob(a, &MF_MT_USER_DATA, blob, 4, &size);
    HRESULT none = IMFAttributes_GetUINT32(a, &MF_MT_SUBTYPE, &u);
    IMFAttributes_CopyAllItems(a, b);
    UINT32 count = 0;
    BOOL same = FALSE;
    IMFAttributes_GetCount(b, &count);
    IMFAttributes_Compare(a, b, MF_ATTRIBUTES_MATCH_ALL_ITEMS, &same);
    printf("mf64 attributes u=%u q=%d d=%.1f guid=%d text=%ls blob=%.4s missing=%08lx copied=%u same=%d\n", u,
           q == 0x100000002ull, d, IsEqualGUID(&g, &MFMediaType_Video), text, blob, (unsigned long)none, count, same);

    IMFMediaType *type = NULL, *types[1], *back = NULL;
    IMFStreamDescriptor *stream = NULL;
    IMFMediaTypeHandler *handler = NULL;
    MFCreateMediaType(&type);
    IMFMediaType_SetGUID(type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(type, &MF_MT_SUBTYPE, &MFVideoFormat_H264);
    types[0] = type;
    MFCreateStreamDescriptor(3, 1, types, &stream);
    DWORD id = 0, n = 0;
    GUID major = {0};
    IMFStreamDescriptor_GetStreamIdentifier(stream, &id);
    IMFStreamDescriptor_GetMediaTypeHandler(stream, &handler);
    IMFMediaTypeHandler_GetMediaTypeCount(handler, &n);
    IMFMediaTypeHandler_GetMediaTypeByIndex(handler, 0, &back);
    IMFMediaTypeHandler_GetMajorType(handler, &major);
    printf("mf64 stream id=%lu types=%lu type=%d video=%d\n", id, n, back == type,
           IsEqualGUID(&major, &MFMediaType_Video));
    IMFMediaType_Release(back);
    IMFMediaTypeHandler_Release(handler);
    ULONG stream_left = IMFStreamDescriptor_Release(stream), type_left = IMFMediaType_Release(type);

    IMFSample *sample = NULL;
    IMFMediaBuffer *first = NULL, *second = NULL, *whole = NULL;
    MFCreateSample(&sample);
    MFCreateMemoryBuffer(16, &first);
    MFCreateMemoryBuffer(16, &second);
    BYTE *p = NULL;
    DWORD max = 0, cur = 0, total = 0;
    IMFMediaBuffer_Lock(first, &p, &max, NULL);
    memcpy(p, "one", 3);
    IMFMediaBuffer_Unlock(first);
    IMFMediaBuffer_SetCurrentLength(first, 3);
    IMFMediaBuffer_Lock(second, &p, NULL, NULL);
    memcpy(p, "two", 3);
    IMFMediaBuffer_SetCurrentLength(second, 3);
    IMFSample_AddBuffer(sample, first);
    IMFSample_AddBuffer(sample, second);
    IMFSample_GetTotalLength(sample, &total);
    IMFSample_ConvertToContiguousBuffer(sample, &whole);
    IMFMediaBuffer_Lock(whole, &p, NULL, &cur);
    LONGLONG time = 0;
    HRESULT untimed = IMFSample_GetSampleTime(sample, &time);
    IMFSample_SetSampleTime(sample, 1234);
    IMFSample_GetSampleTime(sample, &time);
    printf("mf64 sample max=%lu total=%lu joined=%.*s untimed=%08lx time=%lld\n", max, total, (int)cur, (char *)p,
           (unsigned long)untimed, time);

    IMFMediaEventQueue *queue = NULL;
    MFCreateEventQueue(&queue);
    IMFMediaEvent *event = NULL;
    HRESULT empty = queue ? IMFMediaEventQueue_GetEvent(queue, MF_EVENT_FLAG_NO_WAIT, &event) : E_FAIL;
    IMFMediaBuffer_Release(whole);
    ULONG left = IMFMediaBuffer_Release(first) + IMFMediaBuffer_Release(second) + IMFSample_Release(sample) +
                 IMFAttributes_Release(a) + IMFAttributes_Release(b);
    printf("mf64 queue=%08lx released=%d\n", (unsigned long)empty, stream_left + type_left + left == 0);
    return 0;
}
