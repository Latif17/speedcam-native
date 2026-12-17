#ifndef SPEEDCAM_CID_QTCAR_ABI_H
#define SPEEDCAM_CID_QTCAR_ABI_H

/*
 * Clean-room ABI opaque layout definitions for MCU1 2025.20.6 / 2025.38.7
 * Qt 4.8.7 & Tesla QtCar libraries (ARMv7-A hard-float, Thumb-2 Tesla libs).
 *
 * ALL sizes & offsets below were verified via /opt/homebrew/opt/llvm/bin/llvm-objdump
 * and llvm-readelf against extracted 2025.20.6 binaries:
 *
 * 1. Style (libQtCarUIFramework.so.1.0.0):
 *    - _ZN5StyleC2Ev @ 0x005ca1e8: writes QString at +0x00, SharedPointer ptr at +0x04,
 *      ExternalRefCountData* at +0x08.
 *    - _ZN5StyleC2ERK7QString @ 0x00599860: same 12-byte layout.
 *    - _ZN5StyleD2Ev @ 0x004b7a40: reads +0x00..+0x08.
 *    => sizeof(Style) == 12 bytes (align 4). Opaque buffer uses 16 bytes, align 8.
 *
 * 2. LocationCoordinate (libQtCarUtils.so.1.0.0):
 *    - _ZN18LocationCoordinateC2Edd @ 0x001002ec: vptr at +0x00, double lat at +0x08,
 *      double lon at +0x10.
 *    - _ZN19ElevationCoordinateC2Eddi @ 0x0010085c: stores elevation int at +0x18.
 *    => sizeof(LocationCoordinate) == 24 bytes (align 8). Opaque buffer uses 32 bytes, align 8.
 *
 * 3. NativeMaps::MapTransform (libQtCarUIFramework.so.1.0.0):
 *    - _Z24qMetaTypeConstructHelperIN10NativeMaps12MapTransformEEPvPKT_ @ 0x004a1d84:
 *      allocates #0x148 (328) bytes via operator new(unsigned int).
 *    - _ZN10NativeMaps12MapTransformC2Ev @ 0x004b243c: initializes +0x00..+0x144.
 *    - _ZN10NativeMaps12MapTransformC2ERKS0_ @ 0x004a1c7c: copies +0x00..+0x144.
 *    => sizeof(NativeMaps::MapTransform) == 328 (0x148) bytes (align 8).
 *       Opaque buffer uses 384 bytes, align 8.
 *
 * 4. DataValue::ConditionalLocker / LockerBase (libQtCarUtils.so.1.0.0):
 *    - _ZN9DataValue10LockerBaseC2ERS_ @ 0x000c0648: DataValue* at +0x00,
 *      bool locked at +0x04, DataValueThreadStorage* at +0x08.
 *    - _ZN9DataValue17ConditionalLockerC2ERKS_ @ 0x000c17c4: delegates to LockerBaseC2.
 *    - _ZN9DataValue10LockerBaseD2Ev @ 0x000c0764: calls unlock().
 *    => sizeof(DataValue::ConditionalLocker) == 12 bytes (align 4).
 *       Opaque buffer uses 16 bytes, align 8.
 *
 * 5. SkinColor & DisplayImage (libQtCarUIFramework.so.1.0.0):
 *    - _ZN9SkinColorC2Ev @ 0x004f73f4: Skinnable (+0x00, 4B), QString (+0x04, 4B),
 *      QColor (+0x08, 16B) => sizeof(SkinColor) == 24 (0x18) bytes.
 *    - _ZN12DisplayImageD0Ev @ 0x0053819c: passes #0xd8 (216) bytes to _ZdlPvj.
 *    => sizeof(DisplayImage) == 216 (0xd8) bytes.
 *
 * 6. Qt 4.8.7 Core & Gui types (libQtCore.so.4.8.7, libQtGui.so.4.8.7):
 *    - QString: sizeof == 4 bytes (single Data* d pointer).
 *    - QByteArray: sizeof == 4 bytes (single Data* d pointer).
 *    - QVariant: sizeof == 12 bytes (8-byte Data union + 4-byte type/flags word).
 *    - QPixmap (_ZN7QPixmapD0Ev @ 0x00318708): passes #12 to _ZdlPvj => sizeof == 12 bytes.
 *    - QTimer (_ZN6QTimerD0Ev @ 0x00171f30): passes #24 to _ZdlPvj => sizeof == 24 bytes.
 *    - QObject (_ZN7QObjectD0Ev @ 0x0016eb38): passes #8 to _ZdlPvj => sizeof == 8 bytes
 *      (vptr at +0x00, QObjectData* d_ptr at +0x04; QObjectData::children QList<QObject*> at d_ptr+0x0c
 *       verified in _ZN14QObjectPrivateC2Ei @ 0x0016cce4).
 *    - QRect (_ZN11DisplayView8setFrameE5QRect @ 0x00549318): { int x1, y1, x2, y2 } (16 bytes).
 *    - QPointF_f32 (_ZNK10NativeMaps12MapTransform29projectedViewPixelsFromLatLngERK18LocationCoordinate
 *      @ 0x00499c34): ARMv7 HFA { float xp; float yp; } returned in s0, s1.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__cplusplus)
#define SC_ALIGNAS8 alignas(8)
#else
#define SC_ALIGNAS8 _Alignas(8)
#endif

typedef struct {
    SC_ALIGNAS8 uint8_t opaque[16]; /* >= verified sizeof(Style) == 12 */
} ScQtStyleBuf;

typedef struct {
    SC_ALIGNAS8 uint8_t opaque[24]; /* >= verified sizeof(SkinColor) == 24 */
} ScQtSkinColorBuf;

typedef struct {
    SC_ALIGNAS8 uint8_t opaque[32]; /* >= verified sizeof(LocationCoordinate) == 24 */
} ScQtLocationCoordBuf;

typedef struct {
    SC_ALIGNAS8 uint8_t opaque[384]; /* >= verified sizeof(NativeMaps::MapTransform) == 328 (0x148) */
} ScQtMapTransformBuf;

typedef struct {
    SC_ALIGNAS8 uint8_t opaque[16]; /* >= verified sizeof(DataValue::ConditionalLocker) == 12 */
} ScQtConditionalLockerBuf;

typedef struct {
    SC_ALIGNAS8 uint8_t opaque[8]; /* >= verified sizeof(QString) == 4 */
} ScQtStringBuf;

typedef struct {
    SC_ALIGNAS8 uint8_t opaque[8]; /* >= verified sizeof(QByteArray) == 4 */
} ScQtByteArrayBuf;

typedef struct {
    SC_ALIGNAS8 uint8_t opaque[16]; /* >= verified sizeof(QVariant) == 12 */
} ScQtVariantBuf;

typedef struct {
    SC_ALIGNAS8 uint8_t opaque[16]; /* >= verified sizeof(QPixmap) == 12 */
} ScQtPixmapBuf;

typedef struct {
    SC_ALIGNAS8 uint8_t opaque[32]; /* >= verified sizeof(QTimer) == 24 */
} ScQtTimerBuf;

typedef struct {
    SC_ALIGNAS8 uint8_t opaque[224]; /* >= verified sizeof(DisplayImage) == 216 (0xd8) */
} ScQtDisplayImageBuf;

/* ARMv7-A hard-float HFA return type for MapTransform::projectedViewPixelsFromLatLng */
typedef struct {
    float xp;
    float yp;
} ScQPointF32;

typedef struct {
    int32_t i; /* Qt4 QFlags<T> underlying storage (verified 4-byte int, hidden ptr in loadFromData) */
} ScQtFlags;

typedef struct {
    int32_t x1;
    int32_t y1;
    int32_t x2;
    int32_t y2;
} ScQRectI32;

/* Qt 4.8.7 QListData::Data layout (verified via QObjectPrivate / DisplayViewInspector) */
typedef struct {
    int32_t ref;
    int32_t alloc;
    int32_t begin;
    int32_t end;
    uint32_t sharable;
    void *array[1];
} ScQtListData;

typedef struct {
    void *vptr;
    void *q_ptr;
    void *parent;
    ScQtListData *children_d; /* QList<QObject*> d pointer at +0x0c */
} ScQtObjectData;

typedef struct {
    void **vptr;
    ScQtObjectData *d_ptr;
} ScQtObjectBase;

/* Qt 4.8.7 QMetaObject layout (verified via _ZN7QObject16staticMetaObjectE @ 0x259340) */
typedef struct ScQt4MetaObject {
    const struct ScQt4MetaObject *superdata;
    const char *stringdata;
    const uint32_t *data;
    const void *extradata;
} ScQt4MetaObject;

/* Qt::ConnectionType values in Qt 4.8.7 */
enum {
    SC_QT_AUTO_CONNECTION = 0,
    SC_QT_DIRECT_CONNECTION = 1,
    SC_QT_QUEUED_CONNECTION = 2
};

/* InterpolatedValue::EaseType = 2 (Linear/None immediate, verified in DisplayView::setFrame) */
enum {
    SC_EASE_IMMEDIATE = 2
};

/* DisplayView::TouchBehavior bitmask (verified in NotificationItemView::createContainer) */
enum {
    SC_TOUCH_IGNORE_TOUCHES = 0x10
};

/* ImageView::ResizeBehavior (verified in ImageView::setupImage @ 0x56edc8 & draw @ 0x56fe88) */
enum {
    SC_IMAGE_RESIZE_NONE = 0,
    SC_IMAGE_RESIZE_SCALED = 1
};

/* Audio::AudioAnnounce channels created by ChimeController (0=TurnSignal, 2=UserFeedback,
 * 3=RingTone, 4=ActiveSafety, 5=Emergency). Channel 1 (Navigation) does NOT exist in QtCarAudiod
 * and returns NULL from getChannel(1). Speaker zone bitmask uses bits 0..6 (0x7F = all speakers). */
enum {
    SC_AUDIO_ANNOUNCE_USER_FEEDBACK = 2,
    SC_AUDIO_ANNOUNCE_ACTIVE_SAFETY = 4,
    SC_AUDIO_USER_FEEDBACK_TAP_OR_ALERT = 2,
    SC_AUDIO_ZONE_ALL_MASK = 0x7F
};

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_CID_QTCAR_ABI_H */
