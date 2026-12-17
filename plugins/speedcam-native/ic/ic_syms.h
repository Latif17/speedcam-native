#ifndef SPEEDCAM_IC_SYMS_H
#define SPEEDCAM_IC_SYMS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Verified Qt 4.8.7 & Tesla libQtCarUIFramework.so.1.0.0 ABI opaque buffers
 * (2025.20.6 & 2025.38.7 ARMv7-A hard-float, Thumb-2 / ARM32):
 *  - QObject:          8 B  (vptr + QObjectData* d_ptr; _ZN7QObjectC2EPS_)
 *  - QTimer:          24 B  (0x18 B; _ZN6QTimerC2EP7QObject at 0x171e6c)
 *  - QSocketNotifier: 20 B  (0x14 B; _ZN15QSocketNotifierC2EiNS_4TypeEP7QObject at 0x171af8)
 *  - QString:          4 B  (Data* d)
 *  - QByteArray:       4 B  (Data* d)
 *  - QPixmap:         12 B  (DisplayDeviceC2 +0x448..+0x454)
 *  - QColor:             16 B (0x0E B written + align; _ZN6QColorC2Ej at 0x347adc)
 *  - Style:              12 B (_ZN5StyleC2Ev at 0x5ca1e8; _ZN5StyleC1ERK7QString at 0x599860)
 *  - SkinColor:          28 B (Skinnable* + QString + QColor; _ZN9SkinColorC2EPKc at 0x567728)
 *  - LocationCoordinate: 24 B (0x18 B; _ZN18LocationCoordinateD0Ev calls _ZdlPvj(..., 0x18))
 *  - QImage:             12 B (QPaintDevice 8 B + QImageData* 4 B; _ZN6QImageC2Ev)
 *  - QPointF:             8 B (2 x float on Qt 4.8.7 ARMv7-A hard-float HFA)
 */
typedef struct { uint64_t raw[1]; } IcQObjectBuf;             /* >= 8 B */
typedef struct { uint64_t raw[4]; } IcQTimerBuf;              /* >= 24 B */
typedef struct { uint64_t raw[4]; } IcQSocketNotifierBuf;     /* >= 20 B */
typedef struct { uint64_t raw[1]; } IcQStringBuf;             /* >= 4 B */
typedef struct { uint64_t raw[1]; } IcQByteArrayBuf;          /* >= 4 B */
typedef struct { uint64_t raw[2]; } IcQColorBuf;              /* >= 16 B */
typedef struct { uint64_t raw[4]; } IcStyleBuf;               /* >= 12 B */
typedef struct { uint64_t raw[6]; } IcSkinColorBuf;           /* >= 28 B */
typedef struct { uint64_t raw[4]; } IcLocationCoordinateBuf;  /* >= 24 B */
typedef struct { uint64_t raw[4]; } IcQImageBuf;              /* >= 12 B */
typedef struct { float xp; float yp; } IcQPointF32;           /* ARMv7 HFA QPointF (8 B) */

/* Qt 4.8.7 QMetaObject layout (moc revision 6) */
typedef struct IcQMetaObject {
    const struct IcQMetaObject *superdata;
    const char *stringdata;
    const uint32_t *data;
    const void *extradata;
} IcQMetaObject;

/* Qt 4.8.7 QObjectData standard header (qobject.h) */
typedef struct {
    void **vptr;
    void *q_ptr;
    void *parent;
    void *children_d; /* QList<QObject*> QListData::Data* */
} IcQObjectData;

typedef struct {
    void **vptr;
    IcQObjectData *d_ptr;
} IcQObjectLayout;

typedef struct {
    /* Interposed symbols (resolved via RTLD_NEXT; all undefined @plt in QtCarCluster) */
    int (*QApplication_exec)(void);
    void (*TileRenderer_setup)(void *self, void *tile_provider, const void *rect,
                               const void *xform, int composite_type);
    void (*TileRenderer_drawLabels)(void *self, void *painter, const void *region);

    /* QtCarCluster / libQtCarUIFramework / libQtCarUtils */
    float (*ClusterUtils_layoutScale)(void);
    uint8_t (*VehicleUtils_rightHandDrive)(void);
    IcQPointF32 (*MapTransform_projectedViewPixelsFromLatLng)(
        const void *self, const IcLocationCoordinateBuf *coord);
    void (*LocationCoordinate_ctor_dd)(IcLocationCoordinateBuf *self, double lat, double lon);
    void (*LocationCoordinate_dtor)(IcLocationCoordinateBuf *self);

    /* libQtCarUIFramework */
    void *DisplayDevice_mDisplays; /* QLinkedList<DisplayDevice*>* */
    void *(*ViewFactory_createContainer)(void *parent, const IcStyleBuf *style);
    void *(*ViewFactory_createImage)(void *parent, void *display_img, const IcStyleBuf *style);
    void *(*ViewFactory_createLabel)(void *parent, const IcQStringBuf *text, const IcStyleBuf *style);

    void (*DisplayView_show)(void *view, uint8_t visible);
    void (*DisplayView_raise)(void *view, void *other);
    void (*DisplayView_lower)(void *view, void *other);
    void (*DisplayView_moveTo)(void *view, int x, int y, float dur, int ease, float delay);
    void (*DisplayView_resizeTo)(void *view, int w, int h, float dur, int ease, float delay);
    void (*DisplayView_setHeight)(void *view, int h, float dur, int ease, float delay);
    void (*DisplayView_fadeIn)(void *view, float dur, int ease, float delay);
    void (*DisplayView_setBackgroundColor)(void *view, const IcSkinColorBuf *color, float radius);
    void (*DisplayView_setBackgroundOpacity)(void *view, float opacity);
    void (*DisplayView_setUseLayer)(void *view, uint8_t use_layer, uint8_t force);
    void (*DisplayView_viewName)(IcQStringBuf *sret, void *view);

    void (*ImageView_setImageQString)(void *img_view, const IcQStringBuf *path, int resize_behavior);
    void (*ImageView_setImageNineSlice)(void *img_view, const IcQStringBuf *path,
                                        int horiz, int top, int bottom);

    void (*LabelView_setText)(void *lbl_view, const IcQStringBuf *text_by_ref);
    void (*LabelView_setColor)(void *lbl_view, const IcSkinColorBuf *color, uint8_t animate);
    void (*LabelView_setFontSize)(void *lbl_view, int px, uint8_t relayout);
    void (*LabelView_setAlignmentFlags)(void *lbl_view, int flags);
    void (*LabelView_setStyle)(void *lbl_view, const IcStyleBuf *style, uint8_t relayout);

    void (*Style_ctor)(IcStyleBuf *self);
    void (*Style_ctor_qstr)(IcStyleBuf *self, const IcQStringBuf *spec);
    void (*Style_dtor)(IcStyleBuf *self);
    void (*SkinColor_ctor_qcolor)(IcSkinColorBuf *self, const IcQColorBuf *color);
    void (*SkinColor_dtor)(IcSkinColorBuf *self);

    /* libQtCore */
    void (*QObject_ctor)(void *self, void *parent);
    void (*QObject_dtor)(void *self);
    int (*QObject_qt_metacall)(void *self, int call, int id, void **argv);
    const IcQMetaObject *QObject_staticMetaObject;
    void *const *QObject_vtable;

    uint8_t (*QObject_connect)(const void *sender, const char *sig,
                               const void *receiver, const char *slot, int type);
    uint8_t (*QObject_disconnect)(const void *sender, const char *sig,
                                  const void *receiver, const char *slot);

    void (*QTimer_ctor)(IcQTimerBuf *self, void *parent);
    void (*QTimer_dtor)(IcQTimerBuf *self);
    void (*QTimer_start)(IcQTimerBuf *self, int msec);
    void (*QTimer_stop)(IcQTimerBuf *self);
    void (*QTimer_singleShot)(int msec, void *receiver, const char *slot);

    void (*QSocketNotifier_ctor)(IcQSocketNotifierBuf *self, int fd, int type, void *parent);
    void (*QSocketNotifier_dtor)(IcQSocketNotifierBuf *self);
    void (*QSocketNotifier_setEnabled)(IcQSocketNotifierBuf *self, uint8_t enabled);

    void (*QString_fromUtf8)(IcQStringBuf *sret, const char *str, int size);
    void (*QString_ctor)(IcQStringBuf *self);
    void (*QString_dtor)(IcQStringBuf *self);
    void (*QString_toUtf8)(IcQByteArrayBuf *sret, const IcQStringBuf *self);
    void (*QByteArray_dtor)(IcQByteArrayBuf *self);
    char *(*QByteArray_data)(IcQByteArrayBuf *self);

    int (*QListData_size)(const void *list_data);
    void **(*QListData_at)(const void *list_data, int i);

    /* libQtGui */
    void (*QImage_ctor_cstr)(IcQImageBuf *self, const char *file_name, const char *format);
    void (*QImage_dtor)(IcQImageBuf *self);
    uint8_t (*QImage_isNull)(const IcQImageBuf *self);
    int (*QImage_width)(const IcQImageBuf *self);
    int (*QImage_height)(const IcQImageBuf *self);
    void (*QPainter_drawImage_pointf)(void *painter, const IcQPointF32 *pt, const IcQImageBuf *img);

    void (*QColor_ctor_rgba)(IcQColorBuf *self, uint32_t rgb);
    void (*QColor_setRgba)(IcQColorBuf *self, uint32_t rgba);
    void (*QColor_setNamedColor)(IcQColorBuf *self, const IcQStringBuf *name);
} IcSyms;

typedef struct {
    const char *mangled;
    size_t offset;
    uint8_t use_rtld_next;
    uint8_t required;
} IcSymSpec;

/* Resolves all symbols via dlsym(RTLD_DEFAULT/RTLD_NEXT).
 * Fail-closed: returns 0 (true) only if ALL required symbols resolve non-NULL;
 * returns -1 if any required symbol is missing and writes missing_name (if non-NULL). */
int ic_syms_resolve(IcSyms *out, const char **missing_name);

/* Exposed for static parity tests. */
const IcSymSpec *ic_syms_table(size_t *out_count);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_IC_SYMS_H */
