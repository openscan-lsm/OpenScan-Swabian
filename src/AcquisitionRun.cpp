#include "AcquisitionRun.h"
#include "Processing.h"
#include "TimeTaggerPrivate.h"
#include "UniqueFileName.h"

#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>

namespace {

std::string Extension(HistogramFileFormat format) {
    switch (format) {
    case HistogramFileFormat::Hist:
        return ".hist";
    case HistogramFileFormat::HistZst:
        return ".hist.zst";
    }
    throw std::logic_error("Invalid histogram file format");
}

std::string Extension(TagStreamFileFormat format) {
    switch (format) {
    case TagStreamFileFormat::TTDump:
        return ".ttdump";
    case TagStreamFileFormat::TTDumpZst:
        return ".ttdump.zst";
    }
    throw std::logic_error("Invalid tag stream file format");
}

ProcessingParams MakeProcessingParams(TimeTagger_PrivateData *data,
                                      OScDev_Acquisition *acq) {
    uint32_t x, y, width, height;
    OScDev_Acquisition_GetROI(acq, &x, &y, &width, &height);
    double const pixelRate = OScDev_Acquisition_GetPixelRate(acq);
    TaggerConfig const config = MakeTaggerConfig(data);

    ProcessingParams params{
        .width = width,
        .height = height,
        .pixelTime_ps = std::llround(1e12 / pixelRate),
        .numFrames = OScDev_Acquisition_GetNumberOfFrames(acq),
        .lineClockChannel = config.lineClock,
        .syncChannel = config.sync,
        .detectors = {},
        .syncDelay_ps = data->syncDelay_ps,
        .lineDelay_ps = data->lineDelay_ps,
        .maxPhotonPulseWidth_ps = data->maxPhotonPulseWidth_ps,
        .maxDiffTime_ps = data->maxDiffTime_ps,
        .intensityImagesAreCumulative = data->intensityImagesAreCumulative,
        .histogramBins = data->histogramBins,
        .histogramBinWidth_ps = data->histogramBinWidth_ps,
        .histogramFileName = std::nullopt,
        .histogramFileFormat = data->histogramFileFormat,
        .tagStreamFileName = std::nullopt,
        .tagStreamFileFormat = data->tagStreamFileFormat,
        .countRateTimeConstant_ps =
            std::int64_t(data->countRateTimeConstant_ms) * 1'000'000'000,
    };
    for (DetectorConfig const &d : config.detectors)
        params.detectors.push_back({.slot = d.slot,
                                    .leadingChannel = d.leading,
                                    .trailingChannel = d.trailing});

    // File names follow OpenScan-BH_SPC's scheme (FileNamePrefix setting
    // + "_NNNN" index shared by all output files); see UniqueFileName.h.
    // Every format's extension is checked, so that an index is never reused.
    if (data->saveHistograms || data->saveTagStream) {
        std::optional<std::string> const uniqueName =
            UniqueFileName(data->fileNamePrefix,
                           {".ttdump", ".ttdump.zst", ".hist", ".hist.zst"});
        if (!uniqueName)
            throw std::runtime_error(
                "Could not find a unique file name for output files "
                "(prefix '" +
                data->fileNamePrefix + "')");
        if (data->saveHistograms)
            params.histogramFileName =
                *uniqueName + Extension(data->histogramFileFormat);
        if (data->saveTagStream)
            params.tagStreamFileName =
                *uniqueName + Extension(data->tagStreamFileFormat);
    }

    return params;
}

FrameCallback MakeFrameCallback(OScDev_Acquisition *acq) {
    return [acq](std::uint32_t channel, std::span<tcspc::u16 const> pixels) {
        OScDev_Acquisition_CallFrameCallback(
            acq, channel,
            const_cast<void *>(static_cast<void const *>(pixels.data())));
    };
}

std::vector<channel_t> ChannelsToRegister(TimeTagger_PrivateData *data) {
    // The sync channel's inverted edge is not used by the pipeline, and the
    // Time Tagger transmits every registered channel, so at laser sync rates
    // it would cost as much bandwidth as the sync channel itself.
    TaggerConfig const config = MakeTaggerConfig(data);
    std::vector<channel_t> channels = {
        config.sync,
        config.lineClock,
        data->tagger->getInvertedChannel(config.lineClock),
    };
    for (DetectorConfig const &d : config.detectors) {
        channels.push_back(d.leading);
        channels.push_back(d.trailing);
    }
    return channels;
}

} // namespace

AcquisitionRun::AcquisitionRun(OScDev_Device *device, OScDev_Acquisition *acq)
    : device_(device), ctx_(tcspc::context::create()),
      processor_(MakeProcessingPipeline(
          MakeProcessingParams(GetData(device), acq), MakeFrameCallback(acq),
          GetData(device)->countRates, ctx_)),
      processingThread_(
          ctx_->access<tcspc::buffer_accessor>(kTagBufferTrackerName),
          [this, countRates = GetData(device)->countRates](
              ProcessingThread::Outcome outcome, std::string const &message) {
              // No more rate updates after this, on any outcome.
              countRates->Zero();
              switch (outcome) {
              case ProcessingThread::Outcome::Completed:
                  OScDev_Log_Info(
                      device_,
                      ("AcquisitionRun: acquisition complete: " + message)
                          .c_str());
                  break;
              case ProcessingThread::Outcome::Halted:
                  OScDev_Log_Info(device_,
                                  ("AcquisitionRun: " + message).c_str());
                  break;
              case ProcessingThread::Outcome::Failed:
                  OScDev_Log_Error(
                      device_,
                      ("AcquisitionRun: pipeline error: " + message).c_str());
                  break;
              }
          }),
      measurement_(GetData(device)->tagger.get(),
                   ChannelsToRegister(GetData(device)),
                   [this](std::vector<Tag> const &tags, timestamp_t end_time) {
                       return Push(tags, end_time);
                   }) {
    // Constructing the measurement does not wait for it to go live on the
    // hardware. The scan may begin as soon as Arm() returns, so wait here to
    // avoid losing its first tags.
    constexpr std::int64_t syncTimeout_ms = 5000;
    if (!GetData(device)->tagger->sync(syncTimeout_ms))
        throw std::runtime_error("Timed out synchronizing the Time Tagger");
}

bool AcquisitionRun::isRunning() { return measurement_.isRunning(); }

void AcquisitionRun::waitUntilFinished() { measurement_.waitUntilFinished(); }

bool AcquisitionRun::Push(std::vector<Tag> const &tags, timestamp_t end_time) {
    // The consumer having ended (it logged why) is the usual way an
    // acquisition completes; checking here lets isRunning() flip promptly
    // instead of waiting for the next push to bounce end_of_processing
    // back from the buffer.
    if (processingThread_.finished())
        return false;
    if (processor_.push(tags, end_time))
        return true;
    if (processor_.state() == TagStreamProcessor::State::Failed)
        OScDev_Log_Error(device_, ("AcquisitionRun: pipeline error: " +
                                   processor_.message())
                                      .c_str());
    else
        OScDev_Log_Info(device_, ("AcquisitionRun: acquisition complete: " +
                                  processor_.message())
                                     .c_str());
    // libtcspc requires halting the buffer when the upstream ends without
    // flushing it; harmless if the consumer has already exited.
    processingThread_.halt();
    return false;
}
