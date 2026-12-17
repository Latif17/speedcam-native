#ifndef SPEEDCAM_CID_QTCAR_SYMS_H
#define SPEEDCAM_CID_QTCAR_SYMS_H

#include "qtcar_abi.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* QtCore */
    void (*QString_ctor_cstr)(void *self, const char *str);
    void (*QString_fromUtf8)(void *sret_qstr, const char *str, int size);
    void (*QString_dtor)(void *self);
    void (*QString_toUtf8)(void *sret_qba, const void *self);
    void (*QByteArray_dtor)(void *self);
    char *(*QByteArray_data)(void *self);
    void (*QVariant_dtor)(void *self);
    double (*QVariant_toDouble)(const void *self, bool *ok);
    bool (*QVariant_toBool)(const void *self);
    int (*QVariant_toInt)(const void *self, bool *ok);
    void (*QObject_ctor)(void *self, void *parent);
    void (*QObject_dtor)(void *self);
    bool (*QObject_connect)(const void *sender, const char *signal, const void *receiver, const char *method, int type);
    void (*QTimer_ctor)(void *self, void *parent);
    void (*QTimer_dtor)(void *self);
    void (*QTimer_setInterval)(void *self, int msec);
    void (*QTimer_start)(void *self);
    void (*QTimer_stop)(void *self);
    void (*QTimer_singleShot)(int msec, void *receiver, const char *member);

    /* QtGui */
    void (*QPixmap_ctor)(void *self);
    void (*QPixmap_dtor)(void *self);
    bool (*QPixmap_loadFromData)(void *self, const unsigned char *buf, unsigned int len, const char *format, const ScQtFlags *flags);
    void (*QImage_ctor_cstr)(void *self, const char *fileName, const char *format);
    void (*QImage_dtor)(void *self);
    bool (*QImage_isNull)(const void *self);
    int (*QImage_width)(const void *self);
    int (*QImage_height)(const void *self);
    void (*QPainter_drawImage_pointf)(void *painter, const ScQPointF32 *pt, const void *qimg);
    void (*QPainter_fillRect_color)(void *painter, int x, int y, int w, int h, int color);
    void (*QColor_ctor_rgb)(void *self, uint32_t rgb);
    void (*QColor_setRgba)(void *self, uint32_t rgba);

    /* QtCarUtils */
    void *(*QObjectInspector_getObjectFromName)(const void *qstr_name);
    void *(*DataValueManager_instance)(void);
    void *(*DataValueManager_findValue)(void *self, const void *qstr_name);
    bool (*DataValue_isValid)(const void *self);
    void (*DataValue_toString)(void *sret_qstr, const void *self);
    void (*RealDataValue_variant)(void *sret_qvar, const void *self);
    void (*LocationCoordinate_ctor_dd)(void *self, double lat, double lon);
    void (*LocationCoordinate_dtor)(void *self);

    /* QtCarUIFramework */
    void (*Style_ctor_qstr)(void *self, const void *qstr_spec);
    void (*Style_dtor)(void *self);
    void (*SkinColor_ctor_cstr)(void *self, const char *name);
    void (*SkinColor_ctor_qcolor)(void *self, const void *qcolor_ref);
    void (*SkinColor_dtor)(void *self);
    void *(*ViewFactory_createContainer)(void *parent_dv, const void *style_ref);
    void (*ViewFactory_setupContainer)(void *dv, const void *style_ref);
    void *(*ViewFactory_createImage)(void *parent_dv, void *display_image_or_null, const void *style_ref);
    void *(*ViewFactory_createLabel)(void *parent_dv, const void *qstr_text, const void *style_ref);
    void *(*ConstructObj_TouchableDisplayView)(void *parent_dv);
    void (*DisplayView_raise)(void *self, void *above_dv_or_null);
    void (*DisplayView_show)(void *self, bool visible);
    void (*DisplayView_moveTo)(void *self, int x, int y, float duration, int ease_type, float delay);
    void (*DisplayView_resizeTo)(void *self, int w, int h, float duration, int ease_type, float delay);
    void (*DisplayView_setBackgroundColor)(void *self, const void *skin_color_ref, float alpha);
    void (*DisplayView_setTouchBehavior)(void *self, int behavior, bool enabled);
    void (*DisplayView_enable)(void *self, bool enabled, bool recursive);
    void (*DisplayView_setUseLayer)(void *self, bool use_layer, bool immediate);
    void (*DisplayView_relativePositionRect)(void *sret_qrect, const void *self, void *ancestor_dv_or_null);
    bool (*DisplayView_isVisible)(void *self, void *ancestor_dv_or_null);
    void (*DisplayView_viewName)(void *sret_qstr, const void *self);
    void (*DisplayView_update)(void *self);
    void (*ImageView_setImage_pixmap)(void *self, const void *qpixmap_ref);
    void (*ImageView_setImage_scaled)(void *self, const void *qpixmap_ref, int resize_behavior);
    void (*ImageView_setImage_qstr)(void *self, const void *qstr_path, int resize_behavior);
    void (*LabelView_setText)(void *self, const void *qstr_text);
    void (*LabelView_setColor)(void *self, const void *skin_color_ref, bool animated);
    void (*LabelView_setStyle)(void *self, const void *style_ref, bool recursive);
    bool (*VehicleUtils_rightHandDrive)(void);
    void (*MapTransform_ctor)(void *self);
    void (*MapTransform_copy_ctor)(void *self, const void *other);
    void (*MapTransform_assign)(void *self, const void *other);
    void (*MapTransform_dtor)(void *self);
    ScQPointF32 (*MapTransform_projectedViewPixelsFromLatLng)(const void *self, const void *loc_coord_ref);
    void *(*Audio_proxy)(void);
    void (*Audio_asyncAddChime)(
        void *self,
        const int *announce,
        const int *priority,
        const int *param_id,
        const void *qstr_file,
        const int *mute,
        const float *volume,
        const float *adjust_offset,
        const int *zones,
        const int *start_ms,
        const int *end_ms,
        const int *delta_ms,
        void *ctx,
        bool sync_flag);
    void (*Audio_asyncPlayChime)(
        void *self,
        const int *announce,
        const int *priority,
        const int *param_id,
        const int *count,
        void *ctx,
        bool sync_flag);
    void (*Audio_asyncPlaySpeedAssistWarningChime)(
        void *self,
        const int *count,
        void *ctx,
        bool sync_flag);

    /* QtCarGUI */
    void *(*CenterDisplay_create)(int w, int h);
    void (*CenterDisplay_playAudioChime)(void *self, int sound, bool loop, float vol, int zone, int flag);
    void *(*NativeMapView_displayView)(void *self);
    void (*NativeMapView_updateMapTransform)(void *self, const void *map_transform_ref, bool animated);
    ScQPointF32 (*NativeMapView_screenLocation_thunk)(void *map_iface, const void *loc_coord_ref);
    void (*MapMarkerManager_draw)(void *marker_mgr, void *painter);
    void (*RouteLineModel_setRouteLine)(void *self, int trip_seg, int route_id, const void *geo_points, bool is_completed);
    void (*RouteLineModel_clearData)(void *self);

    /* Validation state */
    bool syms_ok;
    const char *first_missing_sym;
    size_t resolved_count;
    size_t total_count;
} ScQtSyms;

typedef void *(*ScSymLookupFn)(const char *mangled, bool use_next);

/* Resolves all required Qt4 and Tesla symbols using `dlsym(RTLD_DEFAULT/RTLD_NEXT)`.
 * If any required symbol is NULL, logs once to stderr and sets `out->syms_ok = false`. */
bool qtcar_syms_resolve(ScQtSyms *out);

/* Testable resolution using custom lookup callback (for host unit tests). */
bool qtcar_syms_resolve_with(ScQtSyms *out, ScSymLookupFn lookup_fn);

/* Returns the static table of required mangled symbol names (for parity tests). */
const char *const *qtcar_syms_required_names(size_t *out_count);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_CID_QTCAR_SYMS_H */
