

OBJECTS_fpp_so += \
	channeloutput/ChannelOutput.o \
	channeloutput/ThreadedChannelOutput.o \
	channeloutput/SerialChannelOutput.o \
	channeloutput/ChannelOutputSetup.o \
	channeloutput/channeloutputthread.o \
	channeloutput/ColorOrder.o \
	channeloutput/Matrix.o \
	channeloutput/PanelMatrix.o \
	channeloutput/PanelInterleaveHandler.o \
	channeloutput/PixelString.o \
	channeloutput/serialutil.o \
	channeloutput/VirtualDisplayBase.o \
    channeloutput/processors/OutputProcessor.o \
    channeloutput/processors/RemapOutputProcessor.o \
    channeloutput/processors/HoldValueOutputProcessor.o \
    channeloutput/processors/SetValueOutputProcessor.o \
    channeloutput/processors/ClampValueOutputProcessor.o \
    channeloutput/processors/ScaleValueOutputProcessor.o \
    channeloutput/processors/BrightnessOutputProcessor.o \
    channeloutput/processors/ColorOrderOutputProcessor.o \
    channeloutput/processors/ThreeToFourOutputProcessor.o \
	channeloutput/processors/OverrideZeroOutputProcessor.o \
    channeloutput/processors/FoldOutputProcessor.o \
	channeloutput/stringtesters/PixelCountStringTester.o \
    channeloutput/stringtesters/PixelFadeStringTester.o \
	channeloutput/stringtesters/PixelStringTester.o \
	channeloutput/stringtesters/PortNumberStringTester.o \
	channeltester/ChannelTester.o \
	channeltester/OutputTester.o \
	channeltester/TestPatternBase.o \
	channeltester/RGBChase.o \
	channeltester/RGBCycle.o \
	channeltester/RGBFill.o \
	channeltester/SingleChase.o \
	command.o \
	commands/Commands.o \
	commands/PlaylistCommands.o \
    commands/EventCommands.o \
    commands/MediaCommands.o \
    commands/VariableCommands.o \
    commands/IfCommand.o \
    commands/Condition.o \
	CapeLicenseNotify.o \
	common.o \
	common_mini.o \
	CurlManager.o \
	e131bridge.o \
	effects.o \
	EPollManager.o \
	Events.o \
	FileMonitor.o \
	fppversion.o \
	framebuffer/FrameBuffer.o \
	framebuffer/IOCTLFrameBuffer.o \
	framebuffer/KMSFrameBuffer.o \
	framebuffer/SocketFrameBuffer.o \
	framebuffer/X11FrameBuffer.o \
	fseq/FSEQFile.o \
	gpio.o \
	httpAPI.o \
	StatusWebSocket.o \
	PluginWebSocket.o \
	fpphttp_compat.o \
	log.o \
	FPPLocale.o \
	MultiSync.o \
	mediadetails.o \
	mediaoutput/MediaOutputBase.o \
	mediaoutput/mediaoutput.o \
	mediaoutput/AES67Manager.o \
	mediaoutput/AudioSourceRegistry.o \
	mediaoutput/AudioLevelMonitor.o \
	mediaoutput/OpusRTPManager.o \
	mediaoutput/RTSPOutputManager.o \
	mediaoutput/PipeWireGraphConfig.o \
	mediaoutput/PipeWireOutputStream.o \
	mediaoutput/DrmCards.o \
	mediaoutput/VideoDisplay.o \
	mediaoutput/GStreamerOut.o \
	mediaoutput/StreamSlotManager.o \
	mediaoutput/V4L2Device.o \
	mediaoutput/VideoInputManager.o \
	mediaoutput/VideoOutputManager.o \
	mqtt.o \
	NetworkController.o \
 	NetworkMonitor.o \
	InternetConnectivityMonitor.o \
	ping.o \
	MDNSManager.o \
	MDNSBackendAvahi.o \
	MDNSBackendBonjour.o \
	WLEDAPIResponder.o \
	WLEDAudioSync.o \
	Player.o \
	OutputMonitor.o \
	overlays/PixelOverlay.o \
    overlays/PixelOverlayEffects.o \
	overlays/PixelOverlayModel.o \
	overlays/PixelOverlayModelFB.o \
	overlays/PixelOverlayModelSub.o \
	overlays/PolarBufferMap.o \
	overlays/TextColorizer.o \
    overlays/WLEDEffects.o \
    overlays/wled/colors.o \
    overlays/wled/FX.o \
    overlays/wled/FX_fcn.o \
    overlays/wled/FX_2Dfcn.o \
	overlays/wled/FXparticleSystem.o \
    overlays/wled/colorpalettes.o \
    overlays/wled/colorutils.o \
    overlays/wled/crgb.o \
    overlays/wled/kiss_fftr.o \
    overlays/wled/kiss_fft.o \
    overlays/wled/noise.o \
    overlays/wled/hsv2rgb.o \
    overlays/wled/util.o \
    overlays/wled/wled.o \
    overlays/wled/wled_math.o \
	playlist/Playlist.o \
	playlist/PlaylistEntryBase.o \
	playlist/PlaylistEntryBoth.o \
	playlist/PlaylistEntryBranch.o \
	playlist/PlaylistEntryCommand.o \
	playlist/PlaylistEntryDynamic.o \
	playlist/PlaylistEntryImage.o \
	playlist/PlaylistEntryMedia.o \
	playlist/PlaylistEntryPause.o \
	playlist/PlaylistEntryPlaylist.o \
	playlist/PlaylistEntryRemap.o \
	playlist/PlaylistEntryScript.o \
	playlist/PlaylistEntrySequence.o \
	playlist/PlaylistEntryURL.o \
	Plugins.o \
	Scheduler.o \
	ScheduleEntry.o \
	scripts.o \
	sensors/IIOSensorSource.o \
	sensors/MultiSensorSource.o \
	sensors/MuxSensorSource.o \
	sensors/Sensors.o \
	sensors/ADS7828.o \
	Sequence.o \
	settings.o \
	SunRise.o \
	Timers.o \
	RecurringTasks.o \
	Variables.o \
	Warnings.o \
    util/GPIOUtils.o \
    util/I2CUtils.o \
    util/SPIUtils.o \
    util/tinyexpr.o \
    util/ExpressionProcessor.o \
	util/TmpFileGPIO.o \
	util/RegExCache.o \
    $(OBJECTS_GPIO_ADDITIONS)

LIBS_fpp_so += \
    -lzstd -lz \
	-ldrogon -ltrantor \
	-ljsoncpp \
	-lm \
	-lcurl \
	-lmosquitto \
	-lcrypto \
	-lutil \
	-ltag \
	-lGraphicsMagick \
	-lGraphicsMagickWand \
	-lGraphicsMagick++ \
    $(LIBS_GPIO_ADDITIONS)

# gstreamer/libdrm are DETECTED in makefiles/common/setup.mk, which plugins
# include too -- the -I and -pthread flags have to be identical everywhere or
# the PCH and the mediaoutput/ class layouts diverge (see the note there).
# Only the core links them, so the libraries are picked up here.  Both
# variables are empty when the library is absent, so no guard is needed.
LIBS_fpp_so += $(GSTREAMER_LIBS) $(LIBDRM_LIBS) $(SAMPLERATE_LIBS) $(PIPEWIRE_LIBS)


util/tinyexpr.o: util/tinyexpr.c Makefile makefiles/*.mk makefiles/platform/*.mk $(PCH_FILE) | fppversion_defines.h
	$(CCACHE) $(CCOMPILER) $(CFLAGS) $(DEPFLAGS) $(CFLAGS_$@) -c $(SRCDIR)$< -o $@

TARGETS += libfpp.$(SHLIB_EXT)
OBJECTS_ALL+=$(OBJECTS_fpp_so)

libfpp.$(SHLIB_EXT): $(OBJECTS_fpp_so) $(DEPS_fpp_so)
	$(CCACHE) $(CC) -shared $(CFLAGS_$@) $(OBJECTS_fpp_so) $(LIBS_fpp_so) $(LIBS_fpp_so_EXTRA) $(LDFLAGS) $(LDFLAGS_fpp_so) -o $@


CXXFLAGS_overlays/wled/FX.o+=-Wno-deprecated-declarations
CXXFLAGS_overlays/wled/FX_fcn.o+=-Wno-deprecated-declarations -Wno-format -Wno-tautological-constant-out-of-range-compare
CXXFLAGS_overlays/PixelOverlay.o+=$(MAGICK_INCLUDE_PATH)
CXXFLAGS_overlays/PixelOverlayEffects.o+=$(MAGICK_INCLUDE_PATH)
CXXFLAGS_overlays/PixelOverlayModel.o+=$(MAGICK_INCLUDE_PATH)
CXXFLAGS_playlist/PlaylistEntryImage.o+=$(MAGICK_INCLUDE_PATH)
CXXFLAGS_channeloutput/VirtualDisplayBase.o+=$(MAGICK_INCLUDE_PATH)
