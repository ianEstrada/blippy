/* Self-contained Direct NVENC C11 host (API v12.1) for D3D11 H.264 encoding.
 * Requires no external Video Codec SDK headers; loads nvEncodeAPI64.dll at runtime.
 */

#include "nvenc_host.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Minimal embedded NVENC API v12.1 ABI definitions (matches nvEncodeAPI.h)
 * ============================================================================ */

#ifdef _WIN32
#define NVENCAPI __stdcall
#else
#define NVENCAPI
#endif

#define NVENCAPI_MAJOR_VERSION 12u
#define NVENCAPI_MINOR_VERSION 1u
#define NVENCAPI_VERSION (NVENCAPI_MAJOR_VERSION | (NVENCAPI_MINOR_VERSION << 24))
#define NVENCAPI_STRUCT_VERSION(ver) \
    ((uint32_t)NVENCAPI_VERSION | ((uint32_t)(ver) << 16) | (0x7u << 28))

#define NV_ENCODE_API_FUNCTION_LIST_VER          NVENCAPI_STRUCT_VERSION(2)
#define NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER NVENCAPI_STRUCT_VERSION(1)
#define NV_ENC_PRESET_CONFIG_VER                 (NVENCAPI_STRUCT_VERSION(4) | (1u << 31))
#define NV_ENC_CONFIG_VER                        (NVENCAPI_STRUCT_VERSION(8) | (1u << 31))
#define NV_ENC_RC_PARAMS_VER                     NVENCAPI_STRUCT_VERSION(1)
#define NV_ENC_INITIALIZE_PARAMS_VER             (NVENCAPI_STRUCT_VERSION(6) | (1u << 31))
#define NV_ENC_CREATE_BITSTREAM_BUFFER_VER       NVENCAPI_STRUCT_VERSION(1)
#define NV_ENC_REGISTER_RESOURCE_VER             NVENCAPI_STRUCT_VERSION(4)
#define NV_ENC_MAP_INPUT_RESOURCE_VER            NVENCAPI_STRUCT_VERSION(4)
#define NV_ENC_PIC_PARAMS_VER                    (NVENCAPI_STRUCT_VERSION(6) | (1u << 31))
#define NV_ENC_LOCK_BITSTREAM_VER                (NVENCAPI_STRUCT_VERSION(1) | (1u << 31))
#define NV_ENC_SEQUENCE_PARAM_PAYLOAD_VER        NVENCAPI_STRUCT_VERSION(1)

typedef uint32_t NVENCSTATUS;
typedef void *NV_ENC_INPUT_PTR;
typedef void *NV_ENC_OUTPUT_PTR;
typedef void *NV_ENC_REGISTERED_PTR;

#define NV_ENC_SUCCESS 0u

/* {6BC82762-4E63-4ca4-AA85-1E50F321F6BF} */
static const GUID kNvEncCodecH264Guid = {
    0x6bc82762, 0x4e63, 0x4ca4, { 0xaa, 0x85, 0x1e, 0x50, 0xf3, 0x21, 0xf6, 0xbf }
};

/* {E7CBC309-4F7A-4b89-AF2A-D537C92BE310} */
static const GUID kNvEncH264ProfileHighGuid = {
    0xe7cbc309, 0x4f7a, 0x4b89, { 0xaf, 0x2a, 0xd5, 0x37, 0xc9, 0x2b, 0xe3, 0x10 }
};

/* {790CDC88-4522-4D7B-9425-BDA9975F7603} */
static const GUID kNvEncCodecHevcGuid = {
    0x790cdc88, 0x4522, 0x4d7b, { 0x94, 0x25, 0xbd, 0xa9, 0x97, 0x5f, 0x76, 0x03 }
};

/* {B514C39A-B55B-40FA-878F-F1253B4DFDEC} */
static const GUID kNvEncHevcProfileMainGuid = {
    0xb514c39a, 0xb55b, 0x40fa, { 0x87, 0x8f, 0xf1, 0x25, 0x3b, 0x4d, 0xfd, 0xec }
};

/* {36850110-3A07-441F-94D5-3670631F91F6} */
static const GUID kNvEncPresetP3Guid = {
    0x36850110, 0x3a07, 0x441f, { 0x94, 0xd5, 0x36, 0x70, 0x63, 0x1f, 0x91, 0xf6 }
};

typedef enum {
    NV_ENC_DEVICE_TYPE_DIRECTX = 0
} NvEncDeviceType;

typedef enum {
    NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX = 0
} NvEncInputResourceType;

typedef enum {
    NV_ENC_INPUT_IMAGE = 0
} NvEncBufferUsage;

typedef enum {
    NV_ENC_BUFFER_FORMAT_NV12 = 0x00000001,
    /* DXGI_FORMAT_B8G8R8A8_UNORM (bytes B,G,R,A in memory) maps to ARGB in NVENC. */
    NV_ENC_BUFFER_FORMAT_ARGB = 0x01000000
} NvEncBufferFormat;

typedef enum {
    NV_ENC_PARAMS_RC_CONSTQP = 0x0,
    NV_ENC_PARAMS_RC_VBR     = 0x1,
    NV_ENC_PARAMS_RC_CBR     = 0x2
} NvEncParamsRcMode;

typedef enum {
    NV_ENC_TUNING_INFO_UNDEFINED         = 0,
    NV_ENC_TUNING_INFO_HIGH_QUALITY      = 1,
    NV_ENC_TUNING_INFO_LOW_LATENCY       = 2,
    NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY = 3,
    NV_ENC_TUNING_INFO_LOSSLESS          = 4
} NvEncTuningInfo;

typedef enum {
    NV_ENC_PIC_STRUCT_FRAME = 0x01
} NvEncPicStruct;

typedef enum {
    NV_ENC_PIC_TYPE_P   = 0x00,
    NV_ENC_PIC_TYPE_B   = 0x01,
    NV_ENC_PIC_TYPE_I   = 0x02,
    NV_ENC_PIC_TYPE_IDR = 0x03
} NvEncPicType;

typedef enum {
    NV_ENC_PIC_FLAG_FORCEINTRA    = 0x1,
    NV_ENC_PIC_FLAG_FORCEIDR      = 0x2,
    NV_ENC_PIC_FLAG_OUTPUT_SPSPPS = 0x4
} NvEncPicFlags;

typedef struct {
    uint32_t qpInterP;
    uint32_t qpInterB;
    uint32_t qpIntra;
} NvEncQp;

typedef struct {
    uint32_t version;
    uint32_t rateControlMode;
    NvEncQp  constQP;
    uint32_t averageBitRate;
    uint32_t maxBitRate;
    uint32_t vbvBufferSize;
    uint32_t vbvInitialDelay;
    uint32_t bitFields;
    NvEncQp  minQP;
    NvEncQp  maxQP;
    NvEncQp  initialRCQP;
    uint32_t temporallayerIdxMask;
    uint8_t  temporalLayerQP[8];
    uint8_t  targetQuality;
    uint8_t  targetQualityLSB;
    uint16_t lookaheadDepth;
    uint8_t  lowDelayKeyFrameScale;
    int8_t   yDcQPIndexOffset;
    int8_t   uDcQPIndexOffset;
    int8_t   vDcQPIndexOffset;
    uint32_t qpMapMode;
    uint32_t multiPass;
    uint32_t alphaLayerBitrateRatio;
    int8_t   cbQPIndexOffset;
    int8_t   crQPIndexOffset;
    uint16_t reserved2;
    uint32_t reserved[4];
} NvEncRcParams;

typedef struct {
    uint32_t overscanInfoPresentFlag;
    uint32_t overscanInfo;
    uint32_t videoSignalTypePresentFlag;
    uint32_t videoFormat;
    uint32_t videoFullRangeFlag;
    uint32_t colourDescriptionPresentFlag;
    uint32_t colourPrimaries;
    uint32_t transferCharacteristics;
    uint32_t colourMatrix;
    uint32_t chromaSampleLocationFlag;
    uint32_t chromaSampleLocationTop;
    uint32_t chromaSampleLocationBot;
    uint32_t bitstreamRestrictionFlag;
    uint32_t timingInfoPresentFlag;
    uint32_t numUnitInTicks;
    uint32_t timeScale;
    uint32_t reserved[12];
} NvEncConfigH264VuiParameters;

typedef struct {
    uint32_t enableTemporalSVC               : 1;
    uint32_t enableStereoMVC                 : 1;
    uint32_t hierarchicalPFrames             : 1;
    uint32_t hierarchicalBFrames             : 1;
    uint32_t outputBufferingPeriodSEI        : 1;
    uint32_t outputPictureTimingSEI          : 1;
    uint32_t outputAUD                       : 1;
    uint32_t disableSPSPPS                   : 1;
    uint32_t outputFramePackingSEI           : 1;
    uint32_t outputRecoveryPointSEI          : 1;
    uint32_t enableIntraRefresh              : 1;
    uint32_t enableConstrainedEncoding       : 1;
    uint32_t repeatSPSPPS                    : 1;
    uint32_t enableVFR                       : 1;
    uint32_t enableLTR                       : 1;
    uint32_t qpPrimeYZeroTransformBypassFlag : 1;
    uint32_t useConstrainedIntraPred         : 1;
    uint32_t enableFillerDataInsertion       : 1;
    uint32_t disableSVCPrefixNalu            : 1;
    uint32_t enableScalabilityInfoSEI        : 1;
    uint32_t singleSliceIntraRefresh         : 1;
    uint32_t enableTimeCode                  : 1;
    uint32_t reservedBitFields               : 10;
    uint32_t level;
    uint32_t idrPeriod;
    uint32_t separateColourPlaneFlag;
    uint32_t disableDeblockingFilterIDC;
    uint32_t numTemporalLayers;
    uint32_t spsId;
    uint32_t ppsId;
    uint32_t adaptiveTransformMode;
    uint32_t fmoMode;
    uint32_t bdirectMode;
    uint32_t entropyCodingMode;
    uint32_t stereoMode;
    uint32_t intraRefreshPeriod;
    uint32_t intraRefreshCnt;
    uint32_t maxNumRefFrames;
    uint32_t sliceMode;
    uint32_t sliceModeData;
    NvEncConfigH264VuiParameters h264VUIParameters;
    uint32_t ltrNumFrames;
    uint32_t ltrTrustMode;
    uint32_t chromaFormatIDC;
    uint32_t maxTemporalLayers;
    uint32_t useBFramesAsRef;
    uint32_t numRefL0;
    uint32_t numRefL1;
    uint32_t reserved1[267];
    void    *reserved2[64];
} NvEncConfigH264;

typedef struct {
    uint32_t level;
    uint32_t tier;
    uint32_t minCUSize;
    uint32_t maxCUSize;
    uint32_t useConstrainedIntraPred           : 1;
    uint32_t disableDeblockAcrossSliceBoundary : 1;
    uint32_t outputBufferingPeriodSEI          : 1;
    uint32_t outputPictureTimingSEI            : 1;
    uint32_t outputAUD                         : 1;
    uint32_t enableLTR                         : 1;
    uint32_t disableSPSPPS                     : 1;
    uint32_t repeatSPSPPS                      : 1;
    uint32_t enableIntraRefresh                : 1;
    uint32_t chromaFormatIDC                   : 2;
    uint32_t pixelBitDepthMinus8               : 3;
    uint32_t enableFillerDataInsertion         : 1;
    uint32_t enableConstrainedEncoding         : 1;
    uint32_t enableAlphaLayerEncoding          : 1;
    uint32_t singleSliceIntraRefresh           : 1;
    uint32_t outputRecoveryPointSEI            : 1;
    uint32_t outputTimeCodeSEI                 : 1;
    uint32_t reservedBitFields                 : 12;
    uint32_t idrPeriod;
    uint32_t intraRefreshPeriod;
    uint32_t intraRefreshCnt;
    uint32_t maxNumRefFramesInDPB;
    uint32_t ltrNumFrames;
    uint32_t vpsId;
    uint32_t spsId;
    uint32_t ppsId;
    uint32_t sliceMode;
    uint32_t sliceModeData;
    uint32_t maxTemporalLayersMinus1;
    NvEncConfigH264VuiParameters hevcVUIParameters;
    uint32_t ltrTrustMode;
    uint32_t useBFramesAsRef;
    uint32_t numRefL0;
    uint32_t numRefL1;
    uint32_t tfLevel;
    uint32_t reserved1[214];
    void    *reserved2[64];
} NvEncConfigHevc;

typedef union {
    NvEncConfigH264 h264Config;
    NvEncConfigHevc hevcConfig;
    uint32_t        reserved[320];
    uint64_t        align_;
} NvEncCodecConfig;

typedef struct {
    uint32_t         version;
    GUID             profileGUID;
    uint32_t         gopLength;
    int32_t          frameIntervalP;
    uint32_t         monoChromeEncoding;
    uint32_t         frameFieldMode;
    uint32_t         mvPrecision;
    NvEncRcParams    rcParams;
    NvEncCodecConfig encodeCodecConfig;
    uint32_t         reserved[278];
    void            *reserved2[64];
} NvEncConfig;

typedef struct {
    uint32_t    version;
    NvEncConfig presetCfg;
    uint32_t    reserved1[255];
    void       *reserved2[64];
} NvEncPresetConfig;

typedef struct {
    uint32_t bits;
    uint32_t reserved1[3];
} NvEncExternalMeHintCountsPerBlockType;

typedef struct {
    uint32_t    version;
    GUID        encodeGUID;
    GUID        presetGUID;
    uint32_t    encodeWidth;
    uint32_t    encodeHeight;
    uint32_t    darWidth;
    uint32_t    darHeight;
    uint32_t    frameRateNum;
    uint32_t    frameRateDen;
    uint32_t    enableEncodeAsync;
    uint32_t    enablePTD;
    uint32_t    bitFields;
    uint32_t    privDataSize;
    void       *privData;
    NvEncConfig *encodeConfig;
    uint32_t    maxEncodeWidth;
    uint32_t    maxEncodeHeight;
    NvEncExternalMeHintCountsPerBlockType maxMEHintCountsPerBlock[2];
    uint32_t    tuningInfo;
    uint32_t    bufferFormat;
    uint32_t    numStateBuffers;
    uint32_t    outputStatsLevel;
    uint32_t    reserved[285];
    void       *reserved2[64];
} NvEncInitializeParams;

typedef struct {
    uint32_t version;
    uint32_t deviceType;
    void    *device;
    void    *reserved;
    uint32_t apiVersion;
    uint32_t reserved1[253];
    void    *reserved2[64];
} NvEncOpenEncodeSessionExParams;

typedef struct {
    uint32_t          version;
    uint32_t          size;
    uint32_t          memoryHeap;
    uint32_t          reserved;
    NV_ENC_OUTPUT_PTR bitstreamBuffer;
    void             *bitstreamBufferPtr;
    uint32_t          reserved1[58];
    void             *reserved2[64];
} NvEncCreateBitstreamBuffer;

typedef struct {
    uint32_t              version;
    uint32_t              resourceType;
    uint32_t              width;
    uint32_t              height;
    uint32_t              pitch;
    uint32_t              subResourceIndex;
    void                 *resourceToRegister;
    NV_ENC_REGISTERED_PTR registeredResource;
    uint32_t              bufferFormat;
    uint32_t              bufferUsage;
    void                 *pInputFencePoint;
    uint32_t              chromaOffset[2];
    uint32_t              reserved1[245];
    void                 *reserved2[61];
} NvEncRegisterResource;

typedef struct {
    uint32_t              version;
    uint32_t              subResourceIndex;
    void                 *inputResource;
    NV_ENC_REGISTERED_PTR registeredResource;
    NV_ENC_INPUT_PTR      mappedResource;
    uint32_t              mappedBufferFmt;
    uint32_t              reserved1[251];
    void                 *reserved2[63];
} NvEncMapInputResource;

typedef union {
    uint8_t  bytes[1552];
    uint64_t align_;
} NvEncCodecPicParams;

typedef struct {
    uint32_t                              version;
    uint32_t                              inputWidth;
    uint32_t                              inputHeight;
    uint32_t                              inputPitch;
    uint32_t                              encodePicFlags;
    uint32_t                              frameIdx;
    uint64_t                              inputTimeStamp;
    uint64_t                              inputDuration;
    NV_ENC_INPUT_PTR                      inputBuffer;
    NV_ENC_OUTPUT_PTR                     outputBitstream;
    void                                 *completionEvent;
    uint32_t                              bufferFmt;
    uint32_t                              pictureStruct;
    uint32_t                              pictureType;
    NvEncCodecPicParams                   codecPicParams;
    NvEncExternalMeHintCountsPerBlockType meHintCountsPerBlock[2];
    void                                 *meExternalHints;
    uint32_t                              reserved1[6];
    void                                 *reserved2[2];
    int8_t                               *qpDeltaMap;
    uint32_t                              qpDeltaMapSize;
    uint32_t                              reservedBitFields;
    uint16_t                              meHintRefPicDist[2];
    NV_ENC_INPUT_PTR                      alphaBuffer;
    void                                 *meExternalSbHints;
    uint32_t                              meSbHintsCount;
    uint32_t                              stateBufferIdx;
    NV_ENC_OUTPUT_PTR                     outputReconBuffer;
    uint32_t                              reserved3[284];
    void                                 *reserved4[57];
} NvEncPicParams;

typedef struct {
    uint32_t  version;
    uint32_t  doNotWait         : 1;
    uint32_t  ltrFrame          : 1;
    uint32_t  getRCStats        : 1;
    uint32_t  reservedBitFields : 29;
    void     *outputBitstream;
    uint32_t *sliceOffsets;
    uint32_t  frameIdx;
    uint32_t  hwEncodeStatus;
    uint32_t  numSlices;
    uint32_t  bitstreamSizeInBytes;
    uint64_t  outputTimeStamp;
    uint64_t  outputDuration;
    void     *bitstreamBufferPtr;
    uint32_t  pictureType;
    uint32_t  pictureStruct;
    uint32_t  frameAvgQP;
    uint32_t  frameSatd;
    uint32_t  ltrFrameIdx;
    uint32_t  ltrFrameBitmap;
    uint32_t  temporalId;
    uint32_t  intraMBCount;
    uint32_t  interMBCount;
    int32_t   averageMVX;
    int32_t   averageMVY;
    uint32_t  alphaLayerSizeInBytes;
    uint32_t  outputStatsPtrSize;
    void     *outputStatsPtr;
    uint32_t  frameIdxDisplay;
    uint32_t  reserved1[220];
    void     *reserved2[63];
    uint32_t  reservedInternal[8];
} NvEncLockBitstream;

typedef struct {
    uint32_t  version;
    uint32_t  inBufferSize;
    uint32_t  spsId;
    uint32_t  ppsId;
    void     *spsppsBuffer;
    uint32_t *outSPSPPSPayloadSize;
    uint32_t  reserved[250];
    void     *reserved2[64];
} NvEncSequenceParamPayload;

typedef NVENCSTATUS (NVENCAPI *PFN_NvEncodeAPIGetMaxSupportedVersion)(uint32_t *version);
typedef NVENCSTATUS (NVENCAPI *PFN_NvEncodeAPICreateInstance)(void *functionList);

typedef NVENCSTATUS (NVENCAPI *PFN_nvEncOpenEncodeSessionEx)(
    NvEncOpenEncodeSessionExParams *openSessionExParams, void **encoder);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncGetEncodePresetConfigEx)(
    void *encoder, GUID encodeGUID, GUID presetGUID, uint32_t tuningInfo,
    NvEncPresetConfig *presetConfig);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncInitializeEncoder)(
    void *encoder, NvEncInitializeParams *createEncodeParams);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncCreateBitstreamBuffer)(
    void *encoder, NvEncCreateBitstreamBuffer *createBitstreamBufferParams);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncDestroyBitstreamBuffer)(
    void *encoder, NV_ENC_OUTPUT_PTR bitstreamBuffer);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncRegisterResource)(
    void *encoder, NvEncRegisterResource *registerResParams);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncUnregisterResource)(
    void *encoder, NV_ENC_REGISTERED_PTR registeredRes);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncMapInputResource)(
    void *encoder, NvEncMapInputResource *mapInputResParams);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncUnmapInputResource)(
    void *encoder, NV_ENC_INPUT_PTR mappedInputBuffer);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncEncodePicture)(
    void *encoder, NvEncPicParams *encodePicParams);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncLockBitstream)(
    void *encoder, NvEncLockBitstream *lockBitstreamBufferParams);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncUnlockBitstream)(
    void *encoder, NV_ENC_OUTPUT_PTR bitstreamBuffer);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncGetSequenceParams)(
    void *encoder, NvEncSequenceParamPayload *sequenceParamPayload);
typedef const char *(NVENCAPI *PFN_nvEncGetLastErrorString)(void *encoder);
typedef NVENCSTATUS (NVENCAPI *PFN_nvEncDestroyEncoder)(void *encoder);

typedef struct {
    uint32_t                         version;
    uint32_t                         reserved;
    void                            *nvEncOpenEncodeSession;
    void                            *nvEncGetEncodeGUIDCount;
    void                            *nvEncGetEncodeProfileGUIDCount;
    void                            *nvEncGetEncodeProfileGUIDs;
    void                            *nvEncGetEncodeGUIDs;
    void                            *nvEncGetInputFormatCount;
    void                            *nvEncGetInputFormats;
    void                            *nvEncGetEncodeCaps;
    void                            *nvEncGetEncodePresetCount;
    void                            *nvEncGetEncodePresetGUIDs;
    void                            *nvEncGetEncodePresetConfig;
    PFN_nvEncInitializeEncoder       nvEncInitializeEncoder;
    void                            *nvEncCreateInputBuffer;
    void                            *nvEncDestroyInputBuffer;
    PFN_nvEncCreateBitstreamBuffer   nvEncCreateBitstreamBuffer;
    PFN_nvEncDestroyBitstreamBuffer  nvEncDestroyBitstreamBuffer;
    PFN_nvEncEncodePicture           nvEncEncodePicture;
    PFN_nvEncLockBitstream           nvEncLockBitstream;
    PFN_nvEncUnlockBitstream         nvEncUnlockBitstream;
    void                            *nvEncLockInputBuffer;
    void                            *nvEncUnlockInputBuffer;
    void                            *nvEncGetEncodeStats;
    PFN_nvEncGetSequenceParams       nvEncGetSequenceParams;
    void                            *nvEncRegisterAsyncEvent;
    void                            *nvEncUnregisterAsyncEvent;
    PFN_nvEncMapInputResource        nvEncMapInputResource;
    PFN_nvEncUnmapInputResource      nvEncUnmapInputResource;
    PFN_nvEncDestroyEncoder          nvEncDestroyEncoder;
    void                            *nvEncInvalidateRefFrames;
    PFN_nvEncOpenEncodeSessionEx     nvEncOpenEncodeSessionEx;
    PFN_nvEncRegisterResource        nvEncRegisterResource;
    PFN_nvEncUnregisterResource      nvEncUnregisterResource;
    void                            *nvEncReconfigureEncoder;
    void                            *reserved1;
    void                            *nvEncCreateMVBuffer;
    void                            *nvEncDestroyMVBuffer;
    void                            *nvEncRunMotionEstimationOnly;
    PFN_nvEncGetLastErrorString      nvEncGetLastErrorString;
    void                            *nvEncSetIOCudaStreams;
    PFN_nvEncGetEncodePresetConfigEx nvEncGetEncodePresetConfigEx;
    void                            *nvEncGetSequenceParamEx;
    void                            *nvEncRestoreEncoderState;
    void                            *nvEncLookaheadPicture;
    void                            *reserved2[275];
} NvEncodeApiFunctionList;

/* Static ABI checks against NVENC API v12.1 x64 Windows layout. */
_Static_assert(sizeof(NvEncOpenEncodeSessionExParams) == 1552, "OpenEncodeSessionExParams size");
_Static_assert(offsetof(NvEncOpenEncodeSessionExParams, apiVersion) == 24, "apiVersion offset");
_Static_assert(sizeof(NvEncCreateBitstreamBuffer) == 776, "CreateBitstreamBuffer size");
_Static_assert(offsetof(NvEncCreateBitstreamBuffer, bitstreamBuffer) == 16, "bitstreamBuffer offset");
_Static_assert(sizeof(NvEncRcParams) == 128, "RcParams size");
_Static_assert(sizeof(NvEncConfigH264VuiParameters) == 112, "VUI size");
_Static_assert(sizeof(NvEncConfigH264) == 1792, "ConfigH264 size");
_Static_assert(offsetof(NvEncConfigH264, h264VUIParameters) == 72, "h264VUIParameters offset");
_Static_assert(sizeof(NvEncCodecConfig) == 1792, "CodecConfig size");
_Static_assert(sizeof(NvEncConfig) == 3584, "Config size");
_Static_assert(offsetof(NvEncConfig, rcParams) == 40, "rcParams offset");
_Static_assert(offsetof(NvEncConfig, encodeCodecConfig) == 168, "encodeCodecConfig offset");
_Static_assert(sizeof(NvEncPresetConfig) == 5128, "PresetConfig size");
_Static_assert(offsetof(NvEncPresetConfig, presetCfg) == 8, "presetCfg offset");
_Static_assert(sizeof(NvEncInitializeParams) == 1808, "InitializeParams size");
_Static_assert(offsetof(NvEncInitializeParams, encodeConfig) == 88, "encodeConfig offset");
_Static_assert(offsetof(NvEncInitializeParams, tuningInfo) == 136, "tuningInfo offset");
_Static_assert(sizeof(NvEncPicParams) == 3360, "PicParams size");
_Static_assert(offsetof(NvEncPicParams, inputBuffer) == 40, "inputBuffer offset");
_Static_assert(offsetof(NvEncPicParams, outputBitstream) == 48, "outputBitstream offset");
_Static_assert(offsetof(NvEncPicParams, codecPicParams) == 80, "codecPicParams offset");
_Static_assert(sizeof(NvEncLockBitstream) == 1552, "LockBitstream size");
_Static_assert(offsetof(NvEncLockBitstream, bitstreamSizeInBytes) == 36, "bitstreamSizeInBytes offset");
_Static_assert(offsetof(NvEncLockBitstream, bitstreamBufferPtr) == 56, "bitstreamBufferPtr offset");
_Static_assert(sizeof(NvEncMapInputResource) == 1544, "MapInputResource size");
_Static_assert(offsetof(NvEncMapInputResource, mappedResource) == 24, "mappedResource offset");
_Static_assert(sizeof(NvEncRegisterResource) == 1536, "RegisterResource size");
_Static_assert(offsetof(NvEncRegisterResource, resourceToRegister) == 24, "resourceToRegister offset");
_Static_assert(offsetof(NvEncRegisterResource, registeredResource) == 32, "registeredResource offset");
_Static_assert(sizeof(NvEncSequenceParamPayload) == 1544, "SequenceParamPayload size");
_Static_assert(offsetof(NvEncSequenceParamPayload, outSPSPPSPayloadSize) == 24, "outSPSPPSPayloadSize offset");
_Static_assert(sizeof(NvEncodeApiFunctionList) == 2552, "FunctionList size");
_Static_assert(offsetof(NvEncodeApiFunctionList, nvEncInitializeEncoder) == 96, "fn InitializeEncoder");
_Static_assert(offsetof(NvEncodeApiFunctionList, nvEncOpenEncodeSessionEx) == 240, "fn OpenEncodeSessionEx");
_Static_assert(offsetof(NvEncodeApiFunctionList, nvEncGetEncodePresetConfigEx) == 320, "fn GetEncodePresetConfigEx");

/* ============================================================================
 * Session implementation
 * ============================================================================ */

#define NVENC_TEX_CACHE_CAP 32

typedef struct {
    HRESULT (__stdcall *QueryInterface)(void *This, const void *riid, void **ppvObject);
    ULONG   (__stdcall *AddRef)(void *This);
    ULONG   (__stdcall *Release)(void *This);
} ComUnknownVtbl;

static void com_add_ref(void *obj) {
    if (obj != NULL) {
        ComUnknownVtbl *vt = *(ComUnknownVtbl **)obj;
        (void)vt->AddRef(obj);
    }
}

static void com_release(void *obj) {
    if (obj != NULL) {
        ComUnknownVtbl *vt = *(ComUnknownVtbl **)obj;
        (void)vt->Release(obj);
    }
}

typedef struct {
    void                 *tex;
    NV_ENC_REGISTERED_PTR registered;
    uint64_t              last_used;
} TexCacheEntry;

struct NvencSession {
    HMODULE                 dll;
    NvEncodeApiFunctionList fn;
    void                   *d3d11_device;
    void                   *encoder;
    NV_ENC_OUTPUT_PTR       bitstream_buf;
    uint32_t                width;
    uint32_t                height;
    uint32_t                fps;
    uint32_t                buffer_format;
    uint32_t                frame_idx;
    uint64_t                use_tick;
    int                     tex_cache_cap;
    TexCacheEntry           tex_cache[NVENC_TEX_CACHE_CAP];
};

static int nvenc_effective_tex_cache_cap(const NvencSession *s) {
    int cap = s->tex_cache_cap;
    if (cap < 0) {
        return 0;
    }
    if (cap > NVENC_TEX_CACHE_CAP) {
        return NVENC_TEX_CACHE_CAP;
    }
    return cap;
}

static int nvenc_find_or_register(NvencSession *s, void *d3d11_tex,
                                  NV_ENC_REGISTERED_PTR *out_reg) {
    int cap = nvenc_effective_tex_cache_cap(s);
    if (cap <= 0) {
        return -1;
    }

    int empty_idx = -1;
    int lru_idx = 0;
    uint64_t lru_tick = UINT64_MAX;

    s->use_tick++;

    for (int i = 0; i < cap; i++) {
        TexCacheEntry *e = &s->tex_cache[i];
        if (e->tex == d3d11_tex && e->registered != NULL) {
            e->last_used = s->use_tick;
            *out_reg = e->registered;
            return 0;
        }
        if (e->tex == NULL && empty_idx < 0) {
            empty_idx = i;
        }
        if (e->last_used < lru_tick) {
            lru_tick = e->last_used;
            lru_idx = i;
        }
    }

    int slot = (empty_idx >= 0) ? empty_idx : lru_idx;
    TexCacheEntry *target = &s->tex_cache[slot];
    if (target->registered != NULL) {
        void *old_tex = target->tex;
        NVENCSTATUS unst = s->fn.nvEncUnregisterResource(s->encoder, target->registered);
        if (unst != NV_ENC_SUCCESS) {
            /* Keep slot intact so nvenc_destroy() still tracks and releases old_tex. */
            return (int)unst;
        }
        target->tex = NULL;
        target->registered = NULL;
        target->last_used = 0;
        com_release(old_tex);
    }

    NvEncRegisterResource reg;
    memset(&reg, 0, sizeof(reg));
    reg.version = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    reg.width = s->width;
    reg.height = s->height;
    reg.pitch = 0; /* Must be 0 for DirectX resources. */
    reg.subResourceIndex = 0;
    reg.resourceToRegister = d3d11_tex;
    reg.bufferFormat = s->buffer_format;
    reg.bufferUsage = NV_ENC_INPUT_IMAGE;

    NVENCSTATUS st = s->fn.nvEncRegisterResource(s->encoder, &reg);
    if (st != NV_ENC_SUCCESS || reg.registeredResource == NULL) {
        return (st != NV_ENC_SUCCESS) ? (int)st : -1;
    }

    com_add_ref(d3d11_tex);
    target->tex = d3d11_tex;
    target->registered = reg.registeredResource;
    target->last_used = s->use_tick;
    *out_reg = reg.registeredResource;
    return 0;
}

int nvenc_create(void *d3d11_device, uint32_t width, uint32_t height, uint32_t fps,
                 uint32_t bitrate_bps, int use_bgra, NvencSession **out) {
    return nvenc_create_ex(d3d11_device, width, height, fps, bitrate_bps, use_bgra, 0, out);
}

int nvenc_create_ex(void *d3d11_device, uint32_t width, uint32_t height, uint32_t fps,
                    uint32_t bitrate_bps, int use_bgra, int codec_hevc, NvencSession **out) {
    if (out != NULL) {
        *out = NULL;
    }
    if (d3d11_device == NULL || out == NULL ||
        width == 0 || height == 0 || fps == 0 || fps > (UINT32_MAX / 2u) || bitrate_bps < 2u) {
        return -1;
    }

    NvencSession *s = (NvencSession *)calloc(1, sizeof(*s));
    if (s == NULL) {
        return -2;
    }

    com_add_ref(d3d11_device);
    s->d3d11_device = d3d11_device;

    s->width = width;
    s->height = height;
    s->fps = fps;
    s->buffer_format = use_bgra ? NV_ENC_BUFFER_FORMAT_ARGB : NV_ENC_BUFFER_FORMAT_NV12;
    /* Keep texture registration cache bounded for both BGRA and zero-staging NV12 paths. */
    s->tex_cache_cap = 4;

    s->dll = LoadLibraryExW(L"nvEncodeAPI64.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (s->dll == NULL) {
        nvenc_destroy(s);
        return -3;
    }

    PFN_NvEncodeAPIGetMaxSupportedVersion get_max_ver =
        (PFN_NvEncodeAPIGetMaxSupportedVersion)(void *)GetProcAddress(
            s->dll, "NvEncodeAPIGetMaxSupportedVersion");
    PFN_NvEncodeAPICreateInstance create_instance =
        (PFN_NvEncodeAPICreateInstance)(void *)GetProcAddress(
            s->dll, "NvEncodeAPICreateInstance");
    if (get_max_ver == NULL || create_instance == NULL) {
        nvenc_destroy(s);
        return -4;
    }

    uint32_t max_ver = 0;
    NVENCSTATUS st = get_max_ver(&max_ver);
    if (st != NV_ENC_SUCCESS) {
        nvenc_destroy(s);
        return (int)st;
    }
    uint32_t required_ver = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
    if (max_ver < required_ver) {
        nvenc_destroy(s);
        return -5;
    }

    s->fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    st = create_instance(&s->fn);
    if (st != NV_ENC_SUCCESS) {
        nvenc_destroy(s);
        return (int)st;
    }

    if (s->fn.nvEncOpenEncodeSessionEx == NULL ||
        s->fn.nvEncGetEncodePresetConfigEx == NULL ||
        s->fn.nvEncInitializeEncoder == NULL ||
        s->fn.nvEncCreateBitstreamBuffer == NULL ||
        s->fn.nvEncDestroyBitstreamBuffer == NULL ||
        s->fn.nvEncRegisterResource == NULL ||
        s->fn.nvEncUnregisterResource == NULL ||
        s->fn.nvEncMapInputResource == NULL ||
        s->fn.nvEncUnmapInputResource == NULL ||
        s->fn.nvEncEncodePicture == NULL ||
        s->fn.nvEncLockBitstream == NULL ||
        s->fn.nvEncUnlockBitstream == NULL ||
        s->fn.nvEncGetSequenceParams == NULL ||
        s->fn.nvEncDestroyEncoder == NULL) {
        nvenc_destroy(s);
        return -6;
    }

    NvEncOpenEncodeSessionExParams open_params;
    memset(&open_params, 0, sizeof(open_params));
    open_params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    open_params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    open_params.device = d3d11_device;
    open_params.apiVersion = NVENCAPI_VERSION;

    st = s->fn.nvEncOpenEncodeSessionEx(&open_params, &s->encoder);
    if (st != NV_ENC_SUCCESS || s->encoder == NULL) {
        s->encoder = NULL;
        nvenc_destroy(s);
        return (st != NV_ENC_SUCCESS) ? (int)st : -7;
    }

    NvEncPresetConfig preset_cfg;
    memset(&preset_cfg, 0, sizeof(preset_cfg));
    preset_cfg.version = NV_ENC_PRESET_CONFIG_VER;
    preset_cfg.presetCfg.version = NV_ENC_CONFIG_VER;

    const GUID *codec_guid = codec_hevc ? &kNvEncCodecHevcGuid : &kNvEncCodecH264Guid;
    const GUID *profile_guid = codec_hevc ? &kNvEncHevcProfileMainGuid : &kNvEncH264ProfileHighGuid;

    st = s->fn.nvEncGetEncodePresetConfigEx(
        s->encoder,
        *codec_guid,
        kNvEncPresetP3Guid,
        NV_ENC_TUNING_INFO_LOW_LATENCY,
        &preset_cfg);
    if (st != NV_ENC_SUCCESS) {
        nvenc_destroy(s);
        return (int)st;
    }

    NvEncConfig cfg = preset_cfg.presetCfg;
    cfg.version = NV_ENC_CONFIG_VER;
    cfg.profileGUID = *profile_guid;
    /* 2 s GOP halves heavy IDR keyframes in intense motion with no quality loss. */
    cfg.gopLength = fps * 2;
    cfg.frameIntervalP = 1; /* 0 B-frames: instant encode, zero reorder delay. */

    /* Strict 1.0x ceiling + 0.50 s VBV smooths fast camera pans without bloating RAM. */
    uint32_t max_bitrate = bitrate_bps;
    uint32_t vbv_size = bitrate_bps / 2u;
    if (vbv_size < 1u) {
        vbv_size = 1u;
    }

    cfg.rcParams.version = NV_ENC_RC_PARAMS_VER;
    cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
    cfg.rcParams.averageBitRate = bitrate_bps;
    cfg.rcParams.maxBitRate = max_bitrate;
    cfg.rcParams.vbvBufferSize = vbv_size;
    cfg.rcParams.vbvInitialDelay = vbv_size;

    NvEncConfigH264VuiParameters *vui = NULL;
    if (codec_hevc) {
        cfg.encodeCodecConfig.hevcConfig.repeatSPSPPS = 1;
        cfg.encodeCodecConfig.hevcConfig.idrPeriod = fps * 2;
        cfg.encodeCodecConfig.hevcConfig.chromaFormatIDC = 1;
        cfg.encodeCodecConfig.hevcConfig.pixelBitDepthMinus8 = 0;
        cfg.encodeCodecConfig.hevcConfig.maxNumRefFramesInDPB = 1;
        vui = &cfg.encodeCodecConfig.hevcConfig.hevcVUIParameters;
    } else {
        cfg.encodeCodecConfig.h264Config.maxNumRefFrames = 1;
        cfg.encodeCodecConfig.h264Config.repeatSPSPPS = 1;
        cfg.encodeCodecConfig.h264Config.idrPeriod = fps * 2;
        vui = &cfg.encodeCodecConfig.h264Config.h264VUIParameters;
    }

    /* Signal BT.709 limited-range colour metadata to match nv12_shader.h. */
    vui->videoSignalTypePresentFlag = 1;
    vui->videoFormat = 5;              /* Unspecified */
    vui->videoFullRangeFlag = 0;       /* Limited range */
    vui->colourDescriptionPresentFlag = 1;
    vui->colourPrimaries = 1;          /* BT.709 */
    vui->transferCharacteristics = 1;  /* BT.709 */
    vui->colourMatrix = 1;             /* BT.709 */

    NvEncInitializeParams init_params;
    memset(&init_params, 0, sizeof(init_params));
    init_params.version = NV_ENC_INITIALIZE_PARAMS_VER;
    init_params.encodeGUID = *codec_guid;
    init_params.presetGUID = kNvEncPresetP3Guid;
    init_params.encodeWidth = width;
    init_params.encodeHeight = height;
    init_params.darWidth = width;
    init_params.darHeight = height;
    init_params.frameRateNum = fps;
    init_params.frameRateDen = 1;
    init_params.enableEncodeAsync = 0;
    init_params.enablePTD = 1;
    init_params.encodeConfig = &cfg;
    init_params.tuningInfo = NV_ENC_TUNING_INFO_LOW_LATENCY;

    st = s->fn.nvEncInitializeEncoder(s->encoder, &init_params);
    if (st != NV_ENC_SUCCESS) {
        nvenc_destroy(s);
        return (int)st;
    }

    NvEncCreateBitstreamBuffer bs_buf;
    memset(&bs_buf, 0, sizeof(bs_buf));
    bs_buf.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;

    st = s->fn.nvEncCreateBitstreamBuffer(s->encoder, &bs_buf);
    if (st != NV_ENC_SUCCESS) {
        nvenc_destroy(s);
        return (int)st;
    }
    s->bitstream_buf = bs_buf.bitstreamBuffer;

    *out = s;
    return 0;
}

static int nvenc_encode_locked(NvencSession *s, void *d3d11_tex, int64_t pts_100ns,
                               int force_idr, NV_ENC_INPUT_PTR *out_mapped,
                               NvEncLockBitstream *out_lock) {
    NV_ENC_REGISTERED_PTR reg_ptr = NULL;
    int rc = nvenc_find_or_register(s, d3d11_tex, &reg_ptr);
    if (rc != 0) {
        return rc;
    }

    NvEncMapInputResource map;
    memset(&map, 0, sizeof(map));
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = reg_ptr;

    NVENCSTATUS st = s->fn.nvEncMapInputResource(s->encoder, &map);
    if (st != NV_ENC_SUCCESS) {
        return (int)st;
    }

    NvEncPicParams pic;
    memset(&pic, 0, sizeof(pic));
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = s->width;
    pic.inputHeight = s->height;
    pic.inputPitch = s->width;
    pic.encodePicFlags = force_idr ? (NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS) : 0;
    pic.frameIdx = s->frame_idx++;
    pic.inputTimeStamp = (uint64_t)pts_100ns;
    pic.inputBuffer = map.mappedResource;
    pic.outputBitstream = s->bitstream_buf;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;

    st = s->fn.nvEncEncodePicture(s->encoder, &pic);
    if (st != NV_ENC_SUCCESS) {
        (void)s->fn.nvEncUnmapInputResource(s->encoder, map.mappedResource);
        return (int)st;
    }

    memset(out_lock, 0, sizeof(*out_lock));
    out_lock->version = NV_ENC_LOCK_BITSTREAM_VER;
    out_lock->outputBitstream = s->bitstream_buf;

    st = s->fn.nvEncLockBitstream(s->encoder, out_lock);
    if (st != NV_ENC_SUCCESS) {
        (void)s->fn.nvEncUnmapInputResource(s->encoder, map.mappedResource);
        return (int)st;
    }

    *out_mapped = map.mappedResource;
    return 0;
}

static int nvenc_unlock_and_unmap(NvencSession *s, NV_ENC_INPUT_PTR mapped) {
    NVENCSTATUS unlock_st = s->fn.nvEncUnlockBitstream(s->encoder, s->bitstream_buf);
    NVENCSTATUS unmap_st = s->fn.nvEncUnmapInputResource(s->encoder, mapped);
    if (unlock_st != NV_ENC_SUCCESS) {
        return (int)unlock_st;
    }
    if (unmap_st != NV_ENC_SUCCESS) {
        return (int)unmap_st;
    }
    return 0;
}

int nvenc_encode_cb(NvencSession *s, void *d3d11_tex, int64_t pts_100ns, int force_idr,
                    nvenc_packet_cb cb, void *user) {
    if (s == NULL || d3d11_tex == NULL || cb == NULL) {
        return -1;
    }

    NV_ENC_INPUT_PTR mapped = NULL;
    NvEncLockBitstream lock;
    int rc = nvenc_encode_locked(s, d3d11_tex, pts_100ns, force_idr, &mapped, &lock);
    if (rc != 0) {
        return rc;
    }

    uint32_t size = lock.bitstreamSizeInBytes;
    if (size > 0 && lock.bitstreamBufferPtr != NULL) {
        int is_idr = (lock.pictureType == NV_ENC_PIC_TYPE_IDR) ? 1 : 0;
        cb((const uint8_t *)lock.bitstreamBufferPtr, size,
           (int64_t)lock.outputTimeStamp, is_idr, user);
    }

    return nvenc_unlock_and_unmap(s, mapped);
}

int nvenc_get_seq_header(NvencSession *s, uint8_t *buf, uint32_t cap, uint32_t *out_len) {
    if (s == NULL || buf == NULL || cap == 0 || out_len == NULL) {
        return -1;
    }
    *out_len = 0;

    NvEncSequenceParamPayload payload;
    memset(&payload, 0, sizeof(payload));
    payload.version = NV_ENC_SEQUENCE_PARAM_PAYLOAD_VER;
    payload.inBufferSize = cap;
    payload.spsId = 0;
    payload.ppsId = 0;
    payload.spsppsBuffer = buf;
    payload.outSPSPPSPayloadSize = out_len;

    return (int)s->fn.nvEncGetSequenceParams(s->encoder, &payload);
}

const char *nvenc_last_error(void *session) {
    NvencSession *s = (NvencSession *)session;
    if (s == NULL || s->encoder == NULL || s->fn.nvEncGetLastErrorString == NULL) {
        return "";
    }
    const char *msg = s->fn.nvEncGetLastErrorString(s->encoder);
    return (msg != NULL) ? msg : "";
}

void nvenc_destroy(NvencSession *s) {
    if (s == NULL) {
        return;
    }

    if (s->encoder != NULL) {
        if (s->fn.nvEncUnregisterResource != NULL) {
            int cap = nvenc_effective_tex_cache_cap(s);
            for (int i = 0; i < cap; i++) {
                if (s->tex_cache[i].registered != NULL) {
                    void *old_tex = s->tex_cache[i].tex;
                    (void)s->fn.nvEncUnregisterResource(s->encoder, s->tex_cache[i].registered);
                    s->tex_cache[i].registered = NULL;
                    s->tex_cache[i].tex = NULL;
                    com_release(old_tex);
                }
            }
        }
        if (s->bitstream_buf != NULL && s->fn.nvEncDestroyBitstreamBuffer != NULL) {
            (void)s->fn.nvEncDestroyBitstreamBuffer(s->encoder, s->bitstream_buf);
            s->bitstream_buf = NULL;
        }
        if (s->fn.nvEncDestroyEncoder != NULL) {
            (void)s->fn.nvEncDestroyEncoder(s->encoder);
        }
        s->encoder = NULL;
    }

    if (s->d3d11_device != NULL) {
        com_release(s->d3d11_device);
        s->d3d11_device = NULL;
    }

    if (s->dll != NULL) {
        FreeLibrary(s->dll);
        s->dll = NULL;
    }

    free(s);
}
