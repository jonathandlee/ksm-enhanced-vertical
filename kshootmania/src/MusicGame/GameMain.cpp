#include "Ini/AudioCalibration.hpp"
#include "Common/SkinPreset.hpp"
#include "ksmaudio/Diagnostics.hpp"
#include "GameMain.hpp"
#include "Common/FrameLog.hpp"
#include "Audio/AudioDefines.hpp"
#include "GameMain.hpp"
#include "GameDefines.hpp"
#include "TurnUtil.hpp"
#include "PlayModeUtil.hpp"
#include "kson/kson.hpp"
#include "Input/PlatformKey.hpp"

namespace MusicGame
{
	namespace
	{
		constexpr double kPlayFinishFadeOutStartSec = 2.4; // TODO: HARD落ちした場合は赤色表示を加えた上で4.8秒にする
		constexpr double kTestPlaySeekMarginSec = 1.0;	   // テストプレイで開始小節より前にシークするマージン(秒)

		Audio::BGM CreateBGM(const kson::ChartData& chartData, const FilePath& parentPath, const PlayOption& playOption, const FolderConfIni& folderConfIni)
		{
			const FilePath filePath = FileSystem::PathAppend(parentPath, Unicode::FromUTF8(chartData.audio.bgm.filename));
			const double volume = chartData.audio.bgm.vol * folderConfIni.volumeScale;
			const double chartOffsetMs = static_cast<double>(chartData.audio.bgm.offset + folderConfIni.offsetMs);
			const double playbackSpeed = playOption.nonZeroPlaybackSpeed();
			const SecondsF offset{ (chartOffsetMs / playbackSpeed + playOption.effectiveGlobalOffsetMs()) / 1000.0 };
			const Audio::LegacyAudioFPMode legacyMode = Audio::DetermineLegacyAudioFPMode(chartData, parentPath);

			return Audio::BGM{ filePath, volume, offset, legacyMode, chartData, parentPath, playOption.playbackSpeed };
		}

		bool ShouldStartFadeOut(const GameStatus& gameStatus)
		{
			if (!gameStatus.playFinishStatus.has_value())
			{
				return false;
			}

			const double secSincePlayFinishPrev = gameStatus.currentTimeSec - gameStatus.playFinishStatus->finishTimeSec;
			return secSincePlayFinishPrev >= kPlayFinishFadeOutStartSec;
		}

		double GetInitialBPM(const kson::ChartData& chartData)
		{
			return chartData.beat.bpm.contains(0) ? chartData.beat.bpm.at(0) : kDefaultBPM;
		}

		// 譜面データを読み込み、Turn変換とPlayModeフィルタを適用
		kson::ChartData LoadChartDataWithTurn(const GameCreateInfo& createInfo, NoteArrangement* pNoteArrangementOut, Optional<SRandomFXAudioMapping>* pSRandomFXAudioMappingOut, std::array<HashSet<kson::Pulse>, kNumSRandomLanesSZ>* pFXChipKeySoundPulsesOut, std::array<HashSet<kson::Pulse>, kson::kNumLaserLanesSZ>* pLaserCurvedPulses, Audio::LegacyLaserTailIntervals* pLegacyLaserTailIntervalsOut)
		{
			auto chartData = FsUtils::HasKsonExtension(createInfo.chartFilePath)
								 ? kson::LoadKsonChartData(createInfo.chartFilePath.toUTF8())
								 : kson::LoadKshChartData(createInfo.chartFilePath.toUTF8());

			// Turn変換を適用
			pNoteArrangementOut->turnTable = MakeTurnTable(createInfo.playOption.turnMode);
			ApplyTurnTable(chartData, pNoteArrangementOut->turnTable);

			// Off/Hideモードフィルタを適用
			ApplyPlayModeFilter(chartData, createInfo.playOption);

			// 譜面上の区間の長さで判定するため、LASERセクションを変更する前に取得
			*pLegacyLaserTailIntervalsOut = Audio::MakeLegacyLaserTailIntervals(chartData);

			// テストプレイの場合、開始小節より手前のノーツを削除
			if (createInfo.playOption.isTestPlayWithStartMeasure())
			{
				const auto tempTimingCache = kson::CreateTimingCache(chartData.beat);
				const int32 startMeasure = *createInfo.playOption.testPlayOption->startMeasure;
				const kson::Pulse startPulse = kson::MeasureIdxToPulse(startMeasure, chartData.beat, tempTimingCache);

				// BT/FXノーツ削除
				for (auto& lane : chartData.note.bt)
				{
					lane.erase(lane.begin(), lane.lower_bound(startPulse));
				}
				for (auto& lane : chartData.note.fx)
				{
					lane.erase(lane.begin(), lane.lower_bound(startPulse));
				}

				// LASERセクションのトリミング
				for (auto& lane : chartData.note.laser)
				{
					auto it = lane.begin();
					while (it != lane.end() && it->first < startPulse)
					{
						const kson::Pulse sectionY = it->first;
						const kson::LaserSection& section = it->second;
						const kson::RelPulse relStart = startPulse - sectionY;

						// セクション全体が開始位置以前にある場合はセクションごと削除
						if (section.v.rbegin()->first <= relStart)
						{
							it = lane.erase(it);
							continue;
						}

						// 開始位置以降の点でセクションを作り直す
						const double valueAtStart = kson::GraphValueAt(section.v, relStart);
						kson::LaserSection newSection;
						newSection.w = section.w;
						newSection.v[0] = kson::GraphPoint(valueAtStart);
						for (auto pointIt = section.v.upper_bound(relStart); pointIt != section.v.end(); ++pointIt)
						{
							newSection.v[pointIt->first - relStart] = pointIt->second;
						}

						it = lane.erase(it);
						lane[startPulse] = std::move(newSection);
						it = lane.upper_bound(startPulse);
					}
				}
			}

			// S-RANDOMの配置を生成して適用
			// (音声エフェクト・キー音は元FXレーン基準のまま扱うため、turn適用前のFXノーツと配置先の対応関係を保持)
			if (createInfo.playOption.turnMode == TurnMode::kSRandom)
			{
				// Hide/Offのレーン種別は判定されないため配置の対象外にする
				const auto isJudged = [](JudgmentPlayMode mode) { return mode == JudgmentPlayMode::kOn || mode == JudgmentPlayMode::kAuto; };
				const bool btEnabled = isJudged(createInfo.playOption.effectiveBtJudgmentPlayMode());
				const bool fxEnabled = isJudged(createInfo.playOption.effectiveFxJudgmentPlayMode());
				const std::array<bool, kNumSRandomLanesSZ> laneEnabled = { btEnabled, btEnabled, btEnabled, btEnabled, fxEnabled, fxEnabled };
				const Array<std::size_t> sRandomNoteLanes = MakeSRandomNoteLanes(chartData, createInfo.playOption.nonZeroPlaybackSpeed(), laneEnabled);
				*pSRandomFXAudioMappingOut = SRandomFXAudioMapping
				{
					.fxLanesForAudio = chartData.note.fx,
					.fxNoteDestinations = MakeFXNoteDestinations(chartData, sRandomNoteLanes),
				};
				if (ApplySRandomNoteLanes(&chartData, sRandomNoteLanes))
				{
					pNoteArrangementOut->sRandomNoteLanes = sRandomNoteLanes;
				}
				else
				{
					// 適用に失敗した場合(同一レーン内でノーツが重なる不正な譜面など)は元の配置のままとし、音声エフェクト・キー音の対応表も適用しない
					Logger << U"[ksm warning] GameMain: Failed to apply S-RANDOM note lanes. The original note arrangement is used.";
					pSRandomFXAudioMappingOut->reset();
				}
			}

			// キー音付きFXチップノーツのpulseを配置後のレーン基準で列挙
			*pFXChipKeySoundPulsesOut = MakeFXChipKeySoundPulses(chartData.audio.keySound.fx.chipEvent, pSRandomFXAudioMappingOut->has_value() ? &(*pSRandomFXAudioMappingOut)->fxNoteDestinations : nullptr);

			// 曲線を持つレーザー点のPulseを列挙
			if (pLaserCurvedPulses != nullptr)
			{
				for (std::size_t laneIdx = 0; laneIdx < kson::kNumLaserLanesSZ; ++laneIdx)
				{
					for (const auto& [y, section] : chartData.note.laser[laneIdx])
					{
						for (const auto& [ry, point] : section.v)
						{
							if (!point.curve.isLinear())
							{
								pLaserCurvedPulses->at(laneIdx).insert(y + ry);
							}
						}
					}
				}
			}

			// レーザーを非カーブのみのグラフへ展開
			for (auto& lane : chartData.note.laser)
			{
				for (auto& [y, section] : lane)
				{
					section = kson::ExpandCurveSegments(section, kson::kCurveSubdivisionInterval);
				}
			}

			// scroll_speedを非カーブのみのグラフへ展開
			chartData.beat.scrollSpeed = kson::ExpandCurveSegments(chartData.beat.scrollSpeed, kson::kCurveSubdivisionInterval);

			// stopをscroll_speedへ焼き込む
			chartData.beat.scrollSpeed = kson::BakeStopIntoScrollSpeed(chartData.beat.scrollSpeed, chartData.beat.stop);

			// 再生速度に応じてBPMをスケーリング
			const double playbackSpeed = createInfo.playOption.playbackSpeed;
			if (playbackSpeed != 1.0)
			{
				for (auto& [pulse, bpm] : chartData.beat.bpm)
				{
					bpm *= playbackSpeed;
				}

				// 基準BPMが設定されている場合はスケーリング
				if (chartData.meta.stdBPM > 0.0)
				{
					chartData.meta.stdBPM *= playbackSpeed;
				}
			}

			return chartData;
		}
	}

	double GameMain::currentChartTime() const
	{
		if (const auto fixed = GaugePresentation::FixtureChartTime())
		{
			if (m_playOption.judgeSetting)
				return (*fixed >= 0 ? std::fmod(*fixed, JudgeSettingSession::kLoopSeconds) : *fixed) + m_playOption.judgeSetting->values.visual / 1000.0;
			return *fixed;
		}
		return m_bgm.posSec().count();
	}
	void GameMain::updateStatus()
	{
		ksmaudio::qa::Scope qaScope{ "game.updateStatus", false };
		const FrameLog::Scope frameLogScope{ "game.status" };
		// 曲の音声の更新
		ksmaudio::qa::Phase("game.BGM.update");
		m_bgm.update();
		if (m_playOption.judgeSetting)
		{
			auto& setting = *m_playOption.judgeSetting;
			if (setting.rebase)
			{
				m_bgm.setSettingsOffset(SecondsF{ m_settingsChartOffset + m_playOption.effectiveGlobalOffsetMs() / 1000.0 });
				Audio::s_scheduling = {};
				if (ksmaudio::IsASIOActive())
					ksmaudio::CancelScheduledSounds();
				m_audioEffectMain.setSettingsDelay(m_playOption.effectiveAudioProcDelayMs() / 1000.0);
				m_laserSlamSE.resetPreviewPlayback();
				m_fxChipSE.resetPreviewPlayback();
				for (auto& lane : m_gameStatus.btLaneStatus)
					lane = ButtonLaneStatus{};
				for (auto& lane : m_gameStatus.fxLaneStatus)
					lane = ButtonLaneStatus{};
				m_judgmentMain->clearTimingFeedback();
				setting.rebase = false;
			}
			if (const auto fixtureTime = GaugePresentation::FixtureChartTime())
			{
				const auto cycles = static_cast<uint64>(Max(0.0, std::floor(*fixtureTime / JudgeSettingSession::kLoopSeconds)));
				if (cycles > setting.loops)
				{
					resetJudgeSettingLoop(std::fmod(*fixtureTime, JudgeSettingSession::kLoopSeconds));
					setting.loops = cycles;
				}
			}
			else if (settingsMusicTime() >= JudgeSettingSession::kLoopSeconds)
				resetJudgeSettingLoop(std::fmod(settingsMusicTime(), JudgeSettingSession::kLoopSeconds));
		}
		if (m_playOption.skinPreview && m_bgm.posSec().count() >= 18.0)
			resetPreview(std::fmod(m_bgm.posSec().count(), 18.0));

		// 再生時間と現在のBPMを取得
		// TODO: SecondsFに統一
		const double currentTimeSec = currentChartTime();
		ksmaudio::qa::GameTime(currentTimeSec);
		const double inputDelaySec = m_playOption.effectiveInputDelayMs() / 1000.0;
		const double laserInputDelaySec = m_playOption.effectiveLaserInputDelayMs() / 1000.0;
		const double audioProcDelaySec = m_playOption.effectiveAudioProcDelayMs() / 1000.0;
		const double timingAdjustSec = m_judgmentMain->timingAdjustOffsetSec();
		const double backendJudgmentCorrectionSec = AudioCalibration::JudgmentCorrectionSec();
		const double currentTimeSecForButtonJudgment = currentTimeSec - inputDelaySec + timingAdjustSec + backendJudgmentCorrectionSec;
		const double currentTimeSecForLaserJudgment = currentTimeSec - inputDelaySec - laserInputDelaySec + timingAdjustSec + backendJudgmentCorrectionSec;
		const double currentTimeSecForAudioProc = currentTimeSec - audioProcDelaySec;
		const kson::Pulse currentPulse = kson::SecToPulse(currentTimeSec, m_chartData.beat, m_timingCache);
		const double currentPulseDouble = kson::SecToPulseDouble(currentTimeSec, m_chartData.beat, m_timingCache);
		const kson::Pulse currentPulseForButtonJudgment = kson::SecToPulse(currentTimeSecForButtonJudgment, m_chartData.beat, m_timingCache);
		const kson::Pulse currentPulseForLaserJudgment = kson::SecToPulse(currentTimeSecForLaserJudgment, m_chartData.beat, m_timingCache);
		const double currentBPM = kson::TempoAt(currentPulse, m_chartData.beat);
		m_gameStatus.currentTimeSec = currentTimeSec;
		m_gameStatus.currentTimeSecForButtonJudgment = currentTimeSecForButtonJudgment;
		m_gameStatus.currentTimeSecForLaserJudgment = currentTimeSecForLaserJudgment;
		m_gameStatus.currentTimeSecForAudioProc = currentTimeSecForAudioProc;
		m_gameStatus.currentPulse = currentPulse;
		m_gameStatus.currentPulseDouble = currentPulseDouble;
		m_gameStatus.currentPulseForButtonJudgment = currentPulseForButtonJudgment;
		m_gameStatus.currentPulseForLaserJudgment = currentPulseForLaserJudgment;
		m_gameStatus.currentBPM = currentBPM;

		// 視点変更を更新
		// (CamStatusにノーツイベントによる値が相対的に反映されるので、判定の更新より先に実行する必要がある)
		m_camSystem.update(m_chartData, m_gameStatus.currentPulse);
		m_viewStatus.camStatus = m_camSystem.status();

		// 傾きを更新
		m_highwayTilt.update(m_chartData, m_gameStatus.currentPulse);
		m_viewStatus.tiltRadians = m_highwayTilt.radians();
		m_viewStatus.tiltRadiansForBgLayer = m_highwayTilt.radiansForBgLayer();

		// 判定の更新
		ksmaudio::qa::Phase("game.judgment");
		{
			const FrameLog::Scope frameLogScope{ "game.judgment" };
			m_judgmentMain->update(m_chartData, m_gameStatus, m_viewStatus);
		}

		if (m_playOption.judgeSetting)
		{
			auto& setting = *m_playOption.judgeSetting;
			setting.finishFrame();
			m_viewStatus.detailedJudgments = setting.counts;
			m_viewStatus.inputTiming = setting.cumulative;
			if (!setting.enabled())
				m_viewStatus.timingFeedback.reset();
		}
		m_viewStatus.timingAdjustMs = timingAdjustOffsetMs();

		// Preserve the original frame-end HARD failure boundary. APS must resolve before finish/lock.
		if (!m_gameStatus.playFinishStatus.has_value() && m_judgmentMain->tryActivateAps(m_viewStatus))
		{
			m_apsJustTriggered = true;
			ksmaudio::qa::Event("APS_SWITCHED_TO_NORMAL", m_gameStatus.currentPulse);
		}

		// HARDゲージ/コースモード落ち判定
		if (!m_playOption.judgeSetting && !m_gameStatus.playFinishStatus.has_value() &&
			(m_viewStatus.effectiveGaugeType == GaugeType::kHardGauge || m_playOption.gameMode == GameMode::kCourseMode) &&
			m_viewStatus.gaugePercentageInt <= kGaugePercentageThresholdHard)
		{
			ksmaudio::qa::Event("JUDGMENT_FINISHED_OR_FAILED", m_gameStatus.currentPulse);
			m_gameStatus.playFinishStatus = PlayFinishStatus{
				.finishTimeSec = currentTimeSec,
				.achievement = Achievement::kNone,
				.isHardFailed = IsHardFailedYN::Yes,
			};

			// HARD落ち効果音を再生
			m_hardFailedSound.play();

			// HARD落ち以降の入力は無視
			m_judgmentMain->lockForExit();
		}

		if (!m_playOption.skinPreview && !m_playOption.judgeSetting && !m_gameStatus.playFinishStatus.has_value() && m_judgmentMain->isFinished())
		{
			ksmaudio::qa::Event("JUDGMENT_FINISHED_OR_FAILED", m_gameStatus.currentPulse);
			m_gameStatus.playFinishStatus = PlayFinishStatus{
				.finishTimeSec = currentTimeSec,
				.achievement = m_judgmentMain->playResult(m_chartData, m_timingCache, currentTimeSec, IsHardFailedYN::No, false).achievement(),
			};
		}
	}

	void GameMain::updateHighwayScroll()
	{
		// ハイスピードを更新
		if (m_isFirstUpdate)
		{
			// ハイスピードメニュー更新前にHighwayScrollを更新してBPMを設定
			m_highwayScroll.update(m_hispeedSettingMenu.hispeedSetting(), m_gameStatus.currentBPM);
		}
		if (!m_playOption.skinPreview && (!m_playOption.judgeSetting || m_playOption.judgeSetting->enabled()))
			m_hispeedSettingMenu.update(m_gameStatus.currentBPM);
		m_highwayScroll.update(m_hispeedSettingMenu.hispeedSetting(), m_gameStatus.currentBPM);
	}

	GameMain::GameMain(const GameCreateInfo& createInfo)
		: m_chartFilePath(createInfo.chartFilePath), m_parentPath(FileSystem::ParentPath(createInfo.chartFilePath)), m_chartData(LoadChartDataWithTurn(createInfo, &m_noteArrangement, &m_sRandomFXAudioMapping, &m_fxChipKeySoundPulses, &m_laserCurvedPulses, &m_legacyLaserTailIntervals)), m_timingCache(kson::CreateTimingCache(m_chartData.beat)), m_playOption(createInfo.playOption), m_settingsChartOffset((m_chartData.audio.bgm.offset + createInfo.folderConfIni.offsetMs) / 1000.0 / createInfo.playOption.nonZeroPlaybackSpeed()), m_judgmentMain(std::make_unique<Judgment::JudgmentMain>(
																																																																																																																							   m_chartData,
																																																																																																																							   m_timingCache,
				 m_fxChipKeySoundPulses,
																																																																																																																							   createInfo.playOption,
																																																																																																																							   createInfo.courseContinuation,
																																																																																																																							   createInfo.playOption.gameMode, m_noteArrangement.turnTable.invertLaserValue)),
		  m_camSystem(m_chartData), m_highwayScroll(m_chartData), m_bgm(CreateBGM(m_chartData, m_parentPath, createInfo.playOption, createInfo.folderConfIni)), m_assistTick(createInfo.assistTickMode), m_laserSlamSE(m_chartData, m_timingCache, m_parentPath, createInfo.playOption.isAutoPlaySE, createInfo.folderConfIni.volumeScale), m_fxChipSE(m_chartData, m_timingCache, m_parentPath, createInfo.playOption.isAutoPlaySE, createInfo.folderConfIni.volumeScale), m_hardFailedSound("se/play_hardfailed.wav"), m_audioEffectMain(m_bgm, m_chartData, m_timingCache, m_parentPath, createInfo.playOption.effectiveAudioProcDelayMs() / 1000.0, m_chartData.audio.bgm.vol * createInfo.folderConfIni.volumeScale), m_hispeedSettingMenu(createInfo.playOption.availableHispeedTypes, createInfo.playOption.hispeedSetting, kson::GetEffectiveStdBPM(m_chartData), GetInitialBPM(m_chartData)), m_previewNativeMovieEnabled(createInfo.playOption.movieEnabled), m_previewMovieVisible(SkinPreset::Current().previewMovieEnabled), m_graphicsMain(std::make_unique<Graphics::GraphicsMain>(m_chartData, m_timingCache, m_fxChipKeySoundPulses, m_parentPath, createInfo.playOption, none, m_previewMovieVisible, m_previewNativeMovieEnabled))
	{
	}

	void GameMain::start()
	{
		ksmaudio::qa::Scope qaScope{ "game.start", true };
		const double globalOffsetSec = m_playOption.effectiveGlobalOffsetMs() / 1000.0;
		m_graphicsMain->prepareMovie(globalOffsetSec);

		if (m_playOption.judgeSetting)
		{
			resetJudgeSettingLoop();
			m_playOption.judgeSetting->loops = 0;
		}
		else if (m_playOption.skinPreview)
		{
			resetPreview();
		}
		else if (m_playOption.isTestPlayWithStartMeasure())
		{
			const int32 startMeasure = *m_playOption.testPlayOption->startMeasure;
			const kson::Pulse startPulse = kson::MeasureIdxToPulse(
				startMeasure, m_chartData.beat, m_timingCache);
			const double startSec = kson::PulseToSec(
				startPulse, m_chartData.beat, m_timingCache);

			// 少し手前から再生開始
			const double seekSec = Max(startSec - kTestPlaySeekMarginSec, 0.0);
			m_bgm.seekPosSec(SecondsF{ seekSec });
			m_graphicsMain->seekMoviePosSec(SecondsF{ seekSec });
			m_bgm.play();
		}
		else
		{
			m_bgm.seekPosSec(-TimeSecBeforeStart(m_graphicsMain->hasMovie()));
			m_bgm.play();
		}
	}

	GameMain::StartFadeOutYN GameMain::update()
	{
		m_apsJustTriggered = false;
		const GameRender::Scope renderScope{ m_renderContext };
		// 一時停止・早送りの制御
		ksmaudio::qa::Phase("game.input");
		if (!m_playOption.skinPreview && !m_playOption.judgeSetting)
			processPlaybackControl();

		// Collect real button edges before judgment; even empty hits produce feedback.
		// Start-held speed controls and exit/menu actions must not trigger ticks.
		const bool inputTickEnabled = !m_playOption.skinPreview && (!m_playOption.judgeSetting || m_playOption.judgeSetting->enabled()) && !m_inputFeedbackLocked && !m_isPaused && !m_gameStatus.playFinishStatus.has_value() && Window::GetState().focused && !KeyConfig::Pressed(kButtonStart) && !KeyConfig::Down(kButtonBack);
		if (inputTickEnabled)
		{
			std::array<bool, kson::kNumBTLanesSZ> btDown{};
			std::array<bool, kson::kNumFXLanesSZ> fxDown{};
			for (size_t i = 0; i < btDown.size(); ++i)
				btDown[i] = KeyConfig::PhysicalDown(static_cast<Button>(kButtonBT_A + i));
			for (size_t i = 0; i < fxDown.size(); ++i)
				fxDown[i] = KeyConfig::PhysicalDown(static_cast<Button>(kButtonFX_L + i));
			m_assistTick.updateInput(btDown, fxDown, true);
		}

		// 状態更新
		updateStatus();
		if (m_isPaused || m_inputFeedbackLocked || m_gameStatus.playFinishStatus.has_value())
		{
			m_judgmentMain->clearTimingFeedback();
			m_viewStatus.timingFeedback.reset();
		}

		// スクロールの更新
		ksmaudio::qa::Phase("game.scroll");
		updateHighwayScroll();

		// 音声エフェクトの更新
		// (S-RANDOM時は元FXレーン基準に変換した押下状態を渡す)
		std::array<Optional<bool>, kson::kNumFXLanesSZ> longFXPressed;
		for (std::size_t i = 0U; i < kson::kNumFXLanesSZ; ++i)
		{
			longFXPressed[i] = m_sRandomFXAudioMapping.has_value()
								   ? sRandomLongFXPressed(i)
								   : m_gameStatus.fxLaneStatus[i].longNotePressed;
		}
		std::array<bool, kson::kNumLaserLanesSZ> laserIsOnOrNone;
		for (std::size_t i = 0U; i < kson::kNumLaserLanesSZ; ++i)
		{
			const auto& laneStatus = m_gameStatus.laserLaneStatus[i];
			laserIsOnOrNone[i] = !laneStatus.noteCursorX.has_value() || laneStatus.isCursorInCriticalJudgmentRange();
		}
		const kson::FXLane<kson::Interval>& fxNoteLanesForAudio = m_sRandomFXAudioMapping.has_value()
																	  ? m_sRandomFXAudioMapping->fxLanesForAudio
																	  : m_chartData.note.fx;
		ksmaudio::qa::Phase("game.effects");
		Optional<FrameLog::Scope> audioEffectsScope{ std::in_place, "game.audioFx" };
		m_audioEffectMain.update(m_bgm, m_chartData, fxNoteLanesForAudio, m_legacyLaserTailIntervals, m_timingCache, {
																							 .longFXPressed = longFXPressed,
																							 .laserIsOnOrNone = laserIsOnOrNone,
																						 },
								 m_playOption.judgeSetting ? kson::SecToPulse(m_gameStatus.currentTimeSec - m_playOption.judgeSetting->values.visual / 1000.0, m_chartData.beat, m_timingCache) : m_gameStatus.currentPulse);
		audioEffectsScope.reset();
		Optional<FrameLog::Scope> soundEffectsScope{ std::in_place, "game.soundEffects" };

		if (ksmaudio::IsASIOActive())
			Audio::BeginScheduledAudioFrame(m_bgm.clockSnapshot(), Scene::DeltaTime());
		// 効果音の更新
		// TODO: SecondsFに統一
		const double currentTimeSec = currentChartTime();
		const double currentTimeSecForAssistTick = currentTimeSec - (m_playOption.judgeSetting ? m_playOption.judgeSetting->values.visual : m_playOption.visualOffsetMs) / 1000.0;
		ksmaudio::qa::Phase("game.assistTick");
		m_assistTick.update(m_chartData, m_timingCache, currentTimeSecForAssistTick);
		ksmaudio::qa::Phase("game.laserSounds");
		if (!m_playOption.judgeSetting || m_playOption.judgeSetting->enabled())
			m_laserSlamSE.update(m_chartData, m_gameStatus);

		// FXチップ効果音の更新
		std::array<Audio::FXChipJudgedStatus, kson::kNumFXLanesSZ> fxChipJudgedStatuses;
		if (m_sRandomFXAudioMapping.has_value())
		{
			// S-RANDOMは元のレーンで再生するため別途処理
			fxChipJudgedStatuses = sRandomFXChipJudgedStatuses();
		}
		else
		{
			for (std::size_t i = 0U; i < kson::kNumFXLanesSZ; ++i)
			{
				fxChipJudgedStatuses[i] = Audio::FXChipJudgedStatus{
					.lastJudgedChipPulse = m_gameStatus.fxLaneStatus[i].lastJudgedChipPulse,
					.lastChipJudgedTimeSec = m_gameStatus.fxLaneStatus[i].lastChipJudgedTimeSec,
				};
			}
		}
		ksmaudio::qa::Phase("game.FXSounds");
		if (!m_playOption.judgeSetting || m_playOption.judgeSetting->enabled())
			m_fxChipSE.update(m_chartData, m_gameStatus, fxChipJudgedStatuses);
		soundEffectsScope.reset();
		const FrameLog::Scope graphicsUpdateScope{ "game.graphicsUpdate" };

		// グラフィックの更新
		ksmaudio::qa::Phase("game.graphicsUpdate");
		// Preview-only display reset; judgments and audio keep advancing.
		if (m_playOption.skinPreview && m_gameStatus.currentTimeSec >= 17.0)
		{
			if (!m_previewResetValues)
				m_previewResetValues = std::pair{ m_viewStatus.score, m_viewStatus.gaugePercentage };
			const double factor = 1.0 - Clamp((m_gameStatus.currentTimeSec - 17.0) / 0.5, 0.0, 1.0);
			m_viewStatus.score = static_cast<int32>(m_previewResetValues->first * factor);
			m_viewStatus.gaugePercentage = m_previewResetValues->second * factor;
			m_viewStatus.gaugePercentageInt = static_cast<int32>(m_viewStatus.gaugePercentage);
		}
		// グラフィックの更新
		m_viewStatus.gaugeVisual = m_gaugePresentation.update(m_viewStatus.gaugePercentage, m_viewStatus.apsProtected,
															  m_apsJustTriggered, m_gameStatus.isPaused, GaugePresentation::FrameDelta(), m_gameStatus.currentTimeSec);
		m_graphicsMain->update(m_gameStatus, m_viewStatus, m_timingCache);

		m_isFirstUpdate = false;

		return ShouldStartFadeOut(m_gameStatus) ? StartFadeOutYN::Yes : StartFadeOutYN::No;
	}

	void GameMain::draw() const
	{
		const GameRender::Scope renderScope{ m_renderContext };
		ksmaudio::qa::Scope qaScope{ "game.draw", false };
		const FrameLog::Scope frameLogScope{ "game.draw" };
		// HighwayScrollのコンテキスト
		// (HighwayScrollからの座標取得の引数を省略するためのもの)
		const Scroll::HighwayScrollContext highwayScrollContext(&m_highwayScroll, &m_chartData.beat, &m_timingCache, &m_gameStatus);

		// 描画実行
		m_graphicsMain->draw(m_chartData, m_laserCurvedPulses, m_timingCache, m_gameStatus, m_viewStatus, highwayScrollContext, m_bgm.duration());
	}

	void GameMain::pauseJudgeSetting(bool paused)
	{
		if (!m_playOption.judgeSetting)
			return;
		if (paused)
			m_bgm.pause();
		else
			m_bgm.play();
		m_isPaused = paused;
		m_gameStatus.isPaused = paused;
	}
	void GameMain::resetJudgeSettingLoop(double musicTime)
	{
		if (!m_playOption.judgeSetting)
			return;
		const double chartTime = musicTime + m_playOption.judgeSetting->values.visual / 1000.0;
		++m_playOption.judgeSetting->loops;
		Audio::s_scheduling = {};
		m_bgm.restartAtChartTime(SecondsF{ chartTime });
		m_judgmentMain->resetSettingsLoop(m_chartData);
		m_assistTick.resetPreviewPlayback();
		m_laserSlamSE.resetPreviewPlayback();
		m_fxChipSE.resetPreviewPlayback();
		m_audioEffectMain.resetPreviewPlayback();
		m_gameStatus = GameStatus{};
		m_viewStatus = ViewStatus{};
		m_gaugePresentation.reset();
		m_highwayTilt = Camera::HighwayTilt{};
		m_camSystem = Camera::CamSystem{ m_chartData };
		m_isFirstUpdate = true;
		m_bgm.play();
	}

	void GameMain::reloadPreviewGraphics(Optional<bool> previewMovieVisible, Optional<bool> previewNativeMovieEnabled)
	{
		const GameRender::Scope renderScope{ m_renderContext };
		if (!m_playOption.skinPreview)
			return;
		const bool movieVisible = previewMovieVisible.value_or(m_previewMovieVisible);
		const bool movieEnabled = previewNativeMovieEnabled.value_or(m_previewNativeMovieEnabled);
		const double layerOrigin = m_graphicsMain->layerFrameOriginTimeSec();
		auto next = std::make_unique<Graphics::GraphicsMain>(m_chartData, m_timingCache, m_fxChipKeySoundPulses, m_parentPath, m_playOption, layerOrigin, movieVisible, movieEnabled);
		next->prepareMovie(m_playOption.effectiveGlobalOffsetMs() / 1000.0);
		next->update(m_gameStatus, m_viewStatus, m_timingCache);
		m_graphicsMain.swap(next);
		m_previewNativeMovieEnabled = movieEnabled;
		m_previewMovieVisible = movieVisible;
	}

	void GameMain::setPreviewMovieVisible(bool visible, Optional<bool> previewNativeMovieEnabled)
	{
		if (!m_playOption.skinPreview)
			return;
		const bool movieEnabled = previewNativeMovieEnabled.value_or(m_previewNativeMovieEnabled);
		if (m_previewMovieVisible == visible && m_previewNativeMovieEnabled == movieEnabled)
			return;
		// The preview uses an unsaved MOVIE draft; ordinary gameplay retains
		// its confirmed PlayOption. Background/layer visibility is independent.
		const bool canShowMovie = !m_chartData.bg.legacy.movie.filename.empty() &&
			(m_chartData.bg.legacy.movie.placement == kson::KshMoviePlacement::kPanel || m_playOption.showBG);
		const bool wasEnabled = canShowMovie && m_previewNativeMovieEnabled && m_previewMovieVisible;
		const bool willBeEnabled = canShowMovie && movieEnabled && visible;
		if (wasEnabled == willBeEnabled)
		{
			m_previewNativeMovieEnabled = movieEnabled;
			m_previewMovieVisible = visible;
			return;
		}
		// Commit both draft values only after renderer preparation succeeds.
		reloadPreviewGraphics(visible, movieEnabled);
	}

	void GameMain::resetPreview(double chartTime)
	{
		if (!m_playOption.skinPreview)
			return;
		// Restart the clock before rebuilding effects so loading time is not
		// added to every 18s cycle. updateStatus catches up from the audio clock.
		Audio::s_scheduling = {};
		m_assistTick.resetPreviewPlayback();
		m_laserSlamSE.resetPreviewPlayback();
		m_fxChipSE.resetPreviewPlayback();
		m_audioEffectMain.resetPreviewPlayback();
		m_bgm.restartAtChartTime(SecondsF{ chartTime });
		m_judgmentMain = std::make_unique<Judgment::JudgmentMain>(m_chartData, m_timingCache, m_fxChipKeySoundPulses, m_playOption, none, GameMode::kNormal, m_noteArrangement.turnTable.invertLaserValue);
		m_gameStatus = GameStatus{};
		m_viewStatus = ViewStatus{};
		m_previewResetValues.reset();
		m_gaugePresentation.reset();
		m_laserSlamSE.resetPreviewPlayback();
		m_fxChipSE.resetPreviewPlayback();
		m_highwayTilt = Camera::HighwayTilt{};
		m_camSystem = Camera::CamSystem{ m_chartData };
		m_isFirstUpdate = true;
		reloadPreviewGraphics();
		m_bgm.play();
	}

	void GameMain::lockForExit()
	{
		m_inputFeedbackLocked = true;
		m_judgmentMain->clearTimingFeedback();
		m_viewStatus.timingFeedback.reset();
		const bool isHardFailed = m_gameStatus.playFinishStatus.has_value() && m_gameStatus.playFinishStatus->isHardFailed;
		m_isAborted = !isHardFailed && !m_judgmentMain->isFinished();
		m_judgmentMain->lockForExit();
	}

	void GameMain::terminate()
	{
		ksmaudio::qa::Scope qaScope{ "game.terminate", true };
		if (!m_playOption.skinPreview && !m_playOption.judgeSetting && !m_playOption.diagnosticSession)
			m_hispeedSettingMenu.saveToConfigIni();
	}

	FilePathView GameMain::chartFilePath() const
	{
		return m_chartFilePath;
	}

	const kson::ChartData& GameMain::chartData() const
	{
		return m_chartData;
	}

	PlayResult GameMain::playResult() const
	{
		ksmaudio::qa::Scope qaScope{ "game.result.calculate", true };
		const IsHardFailedYN isHardFailed{ m_gameStatus.playFinishStatus.has_value() && m_gameStatus.playFinishStatus->isHardFailed };
		return m_judgmentMain->playResult(m_chartData, m_timingCache, m_gameStatus.currentTimeSec, isHardFailed, m_isAborted);
	}

	Optional<bool> GameMain::sRandomLongFXPressed(std::size_t fxLaneIdx) const
	{
		const SRandomFXAudioMapping& mapping = *m_sRandomFXAudioMapping;
		const kson::Pulse currentPulse = m_gameStatus.currentPulseForButtonJudgment;

		// 元のFXレーンで現在通過中のロングノーツを取得
		const auto& lane = mapping.fxLanesForAudio[fxLaneIdx];
		const auto itr = kson::ValueItrAt(lane, currentPulse);
		if (itr == lane.end())
		{
			return none;
		}
		const auto& [y, note] = *itr;
		if (currentPulse < y || y + note.length <= currentPulse)
		{
			return none;
		}

		// S-RANDOM適用後の配置先レーンでそのノーツを押下中かどうかを調べる
		const auto destItr = mapping.fxNoteDestinations[fxLaneIdx].find(y);
		if (destItr == mapping.fxNoteDestinations[fxLaneIdx].end())
		{
			return none;
		}
		const std::size_t destLaneIdx = destItr->second;
		const ButtonLaneStatus& laneStatus = destLaneIdx < kson::kNumBTLanesSZ
												 ? m_gameStatus.btLaneStatus[destLaneIdx]
												 : m_gameStatus.fxLaneStatus[destLaneIdx - kson::kNumBTLanesSZ];
		return laneStatus.currentLongNotePulse == y;
	}

	std::array<Audio::FXChipJudgedStatus, kson::kNumFXLanesSZ> GameMain::sRandomFXChipJudgedStatuses() const
	{
		const SRandomFXAudioMapping& mapping = *m_sRandomFXAudioMapping;

		std::array<Audio::FXChipJudgedStatus, kson::kNumFXLanesSZ> judgedStatuses;
		for (std::size_t fxLaneIdx = 0U; fxLaneIdx < kson::kNumFXLanesSZ; ++fxLaneIdx)
		{
			// 全レーンの最後に判定されたチップのうち、元のFXレーン由来のもので最も新しいものを採用
			for (std::size_t destLaneIdx = 0U; destLaneIdx < kNumSRandomLanesSZ; ++destLaneIdx)
			{
				const ButtonLaneStatus& laneStatus = destLaneIdx < kson::kNumBTLanesSZ
														 ? m_gameStatus.btLaneStatus[destLaneIdx]
														 : m_gameStatus.fxLaneStatus[destLaneIdx - kson::kNumBTLanesSZ];
				if (laneStatus.lastChipJudgedTimeSec <= judgedStatuses[fxLaneIdx].lastChipJudgedTimeSec)
				{
					continue;
				}
				const auto destItr = mapping.fxNoteDestinations[fxLaneIdx].find(laneStatus.lastJudgedChipPulse);
				if (destItr == mapping.fxNoteDestinations[fxLaneIdx].end() || destItr->second != destLaneIdx)
				{
					continue;
				}
				judgedStatuses[fxLaneIdx] = Audio::FXChipJudgedStatus{
					.lastJudgedChipPulse = laneStatus.lastJudgedChipPulse,
					.lastChipJudgedTimeSec = laneStatus.lastChipJudgedTimeSec,
				};
			}
		}
		return judgedStatuses;
	}

	int32 GameMain::timingAdjustOffsetMs() const
	{
		return static_cast<int32>(Round(-m_judgmentMain->timingAdjustOffsetSec() * 1000.0));
	}

	void GameMain::startBGMFadeOut(Duration duration)
	{
		m_bgm.setFadeOut(duration);
	}

	void GameMain::processPlaybackControl()
	{
		const bool isCtrlPressed = PlatformKey::KeyCommandControl.pressed();
		const bool isAltPressed = KeyAlt.pressed();

		// 一時停止/再開(Ctrl+Enter)
		if (isCtrlPressed && KeyEnter.down())
		{
			if (m_isPaused)
			{
				m_bgm.play();
				m_isPaused = false;
			}
			else
			{
				m_bgm.pause();
				m_isPaused = true;
			}
			m_gameStatus.isPaused = m_isPaused;
			m_judgmentMain->clearTimingFeedback();
			m_viewStatus.timingFeedback.reset();
		}

		// 早送り(Ctrl+Right)
		if (!m_isPaused && isCtrlPressed && !isAltPressed && KeyRight.pressed())
		{
			// 押した瞬間は即時シーク、長押し中は一定間隔でシーク
			if (KeyRight.down() || m_fastForwardStopwatch.ms() >= 60)
			{
				const auto currentPos = m_bgm.posSec();
				const auto newPos = currentPos + SecondsF{ 1.0 };
				m_bgm.seekPosSec(newPos);
				m_judgmentMain->clearTimingFeedback();
				m_viewStatus.timingFeedback.reset();
				m_graphicsMain->seekMoviePosSec(newPos);
				m_graphicsMain->seekMoviePosSec(newPos);
				m_fastForwardStopwatch.restart();
			}
		}
		else
		{
			m_fastForwardStopwatch.restart();
		}

		// 手動タイミング調整(Ctrl+Alt+矢印で±5ms、Ctrl+Alt+Shift+矢印で±1ms)
		if (isCtrlPressed && isAltPressed)
		{
			if (m_syncAdjustStopwatch.ms() >= 120)
			{
				const bool isShiftPressed = KeyShift.pressed();
				const double stepMs = isShiftPressed ? 1.0 : 5.0;
				if (KeyRight.pressed())
				{
					m_judgmentMain->addTimingAdjustOffset(stepMs / 1000.0);
					m_syncAdjustStopwatch.restart();
				}
				else if (KeyLeft.pressed())
				{
					m_judgmentMain->addTimingAdjustOffset(-stepMs / 1000.0);
					m_syncAdjustStopwatch.restart();
				}
			}
		}
		else
		{
			m_syncAdjustStopwatch.restart();
		}
	}
}
