#include "ww_core.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <new>
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_allocator.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"
#include "frontend.h"
#include "frontend_util.h"

#define BINS 40
#define WIN_MAX 20
#define RES_VARS 24                               /* streaming state of the convolutions */

using Ops = tflite::MicroMutableOpResolver<20>;

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif
struct ww {
#ifdef ESP_PLATFORM                               /* a few kB: keep them out of the scarce internal memory */
    static void *operator new(size_t n, const std::nothrow_t &) noexcept { return heap_caps_aligned_alloc(16, n, MALLOC_CAP_SPIRAM); }
    static void operator delete(void *p) { free(p); }
    static void operator delete(void *p, const std::nothrow_t &) { free(p); }
#endif
    const tflite::Model *model;
    Ops ops;
    tflite::MicroAllocator *alloc;
    tflite::MicroInterpreter *in;
    alignas(tflite::MicroInterpreter) uint8_t in_mem[sizeof(tflite::MicroInterpreter)];
    struct FrontendState fe;
    bool fe_ok;
    int stride, have, window, n, at, warm;
    float hist[WIN_MAX];
};

static bool frontend_open(ww *w)
{
    /* the settings microWakeWord models are trained with */
    struct FrontendConfig c;
    FrontendFillConfigWithDefaults(&c);
    c.window.size_ms = 30; c.window.step_size_ms = 10;
    c.filterbank.num_channels = BINS; c.filterbank.lower_band_limit = 125.0f; c.filterbank.upper_band_limit = 7500.0f;
    c.noise_reduction.smoothing_bits = 10; c.noise_reduction.even_smoothing = 0.025f; c.noise_reduction.odd_smoothing = 0.06f;
    c.noise_reduction.min_signal_remaining = 0.05f;
    c.pcan_gain_control.enable_pcan = 1; c.pcan_gain_control.strength = 0.95f; c.pcan_gain_control.offset = 80.0f; c.pcan_gain_control.gain_bits = 21;
    c.log_scale.enable_log = 1; c.log_scale.scale_shift = 6;
    return FrontendPopulateState(&c, &w->fe, 16000);
}

static TfLiteStatus add_ops(Ops &o)
{
    TF_LITE_ENSURE_STATUS(o.AddCallOnce()); TF_LITE_ENSURE_STATUS(o.AddVarHandle()); TF_LITE_ENSURE_STATUS(o.AddReadVariable());
    TF_LITE_ENSURE_STATUS(o.AddAssignVariable()); TF_LITE_ENSURE_STATUS(o.AddReshape()); TF_LITE_ENSURE_STATUS(o.AddStridedSlice());
    TF_LITE_ENSURE_STATUS(o.AddConcatenation()); TF_LITE_ENSURE_STATUS(o.AddConv2D()); TF_LITE_ENSURE_STATUS(o.AddDepthwiseConv2D());
    TF_LITE_ENSURE_STATUS(o.AddMul()); TF_LITE_ENSURE_STATUS(o.AddAdd()); TF_LITE_ENSURE_STATUS(o.AddMean());
    TF_LITE_ENSURE_STATUS(o.AddFullyConnected()); TF_LITE_ENSURE_STATUS(o.AddLogistic()); TF_LITE_ENSURE_STATUS(o.AddQuantize());
    TF_LITE_ENSURE_STATUS(o.AddAveragePool2D()); TF_LITE_ENSURE_STATUS(o.AddMaxPool2D()); TF_LITE_ENSURE_STATUS(o.AddPad());
    TF_LITE_ENSURE_STATUS(o.AddPack()); return o.AddSplitV();
}

static const char *open_(ww *w, const uint8_t *m, size_t len, uint8_t *arena, size_t arena_len)
{
    flatbuffers::Verifier v(m, len);
    if (len < 1000 || !tflite::VerifyModelBuffer(v)) return "not a TensorFlow Lite model";
    w->model = tflite::GetModel(m);
    if (w->model->version() != TFLITE_SCHEMA_VERSION) return "unknown model version";
    if (add_ops(w->ops) != kTfLiteOk) return "operators";
    w->alloc = tflite::MicroAllocator::Create(arena, arena_len);
    tflite::MicroResourceVariables *rv = w->alloc ? tflite::MicroResourceVariables::Create(w->alloc, RES_VARS) : nullptr;
    if (!rv) return "memory";
    w->in = new (w->in_mem) tflite::MicroInterpreter(w->model, w->ops, w->alloc, rv);
    if (w->in->AllocateTensors() != kTfLiteOk) return "the model does not fit or uses an unknown operator";
    const TfLiteTensor *i = w->in->input(0), *o = w->in->output(0);
    if (!i || !o || i->type != kTfLiteInt8 || i->dims->size != 3 || i->dims->data[0] != 1 || i->dims->data[2] != BINS || i->dims->data[1] < 1 || i->dims->data[1] > 10)
        return "not a wake-word model (input)";
    if ((o->type != kTfLiteUInt8 && o->type != kTfLiteInt8) || o->bytes != 1) return "not a wake-word model (output)";
    if (!(i->params.scale > 0)) return "not a wake-word model (scale)";
    w->stride = i->dims->data[1];
    if (!frontend_open(w)) return "memory (sound front end)";
    w->fe_ok = true;
    return nullptr;
}

ww_t *ww_open(const uint8_t *model, size_t len, int window, uint8_t *arena, size_t arena_len, const char **err)
{
    ww *w = new (std::nothrow) ww();
    if (!w) { *err = "memory"; return nullptr; }
    w->window = window < 1 ? 1 : window > WIN_MAX ? WIN_MAX : window;
    *err = open_(w, model, len, arena, arena_len);
    if (*err) { ww_close(w); return nullptr; }
    ww_reset(w);
    return w;
}

void ww_close(ww_t *w)
{
    if (!w) return;
    if (w->fe_ok) FrontendFreeStateContents(&w->fe);
    if (w->in) w->in->~MicroInterpreter();
    delete w;
}

void ww_reset(ww_t *w)
{
    w->in->Reset();                               /* clears the streaming state */
    FrontendReset(&w->fe);
    w->have = w->n = w->at = 0;
    w->warm = 100 / w->stride;                    /* the first second: the front end and the network settle */
}

float ww_feed(ww_t *w, const int16_t pcm[160])
{
    size_t left = 160;
    float res = -1;
    while (left) {
        size_t used = 0;
        struct FrontendOutput f = FrontendProcessSamples(&w->fe, pcm, left, &used);
        pcm += used; left -= used;
        if (!used && !f.size) break;
        if (f.size != BINS) continue;
        TfLiteTensor *i = w->in->input(0);
        int8_t *q = i->data.int8 + w->have * BINS;
        for (int k = 0; k < BINS; k++) {
            long x = lroundf(f.values[k] * 0.0390625f / i->params.scale) + i->params.zero_point;   /* 1/25.6: the training scale */
            q[k] = (int8_t)(x < -128 ? -128 : x > 127 ? 127 : x);
        }
        if (++w->have < w->stride) continue;
        w->have = 0;
        if (w->in->Invoke() != kTfLiteOk) continue;
        const TfLiteTensor *o = w->in->output(0);
        const int raw = o->type == kTfLiteUInt8 ? o->data.uint8[0] : o->data.int8[0];
        w->hist[w->at] = (raw - o->params.zero_point) * o->params.scale;
        w->at = (w->at + 1) % w->window;
        if (w->n < w->window) w->n++;
        if (w->warm) { w->warm--; res = 0; continue; }
        float s = 0;
        for (int k = 0; k < w->n; k++) s += w->hist[k];
        res = s / w->window;
    }
    return res;
}

size_t ww_arena_used(const ww_t *w) { return w->in->arena_used_bytes(); }
