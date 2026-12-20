#pragma once

#include <BS_thread_pool.hpp>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <efsw/efsw.hpp>
#include <d3dcommon.h>
#include <thread>
#include <winrt/base.h>

// (44j) 74: cache format change (content store, SKIP_VALIDATION, source fingerprint in Info.ini).
// (46j) 77: per-directory source stamps (include closure of each shader source) replace the single
// Data/Shaders fingerprint, and blob file names carry a hash of their compile inputs (defines, flags,
// compiler), so a changed source drops only its own shader type and changed defines are never reused.
// A bump still drops every shader type at once (the content store is kept).
// (S4) 78: GetLightingShaderDefines maps "Visibility Rules: New" to VISIBILITY_CONTRACT (s4-definitions amendment 9).
static constexpr REL::Version SHADER_CACHE_VERSION = { 0, 0, 0, 78 };

using namespace std::chrono;

namespace ShaderConstants
{
	struct LightingPS
	{
		static const LightingPS& Get()
		{
			static LightingPS instance = REL::Module::IsVR() ? GetVR() : GetFlat();
			return instance;
		}

		static LightingPS GetFlat()
		{
			return LightingPS{};
		}

		static LightingPS GetVR()
		{
			return LightingPS{
				.AmbientColor = 24,
				.FogColor = 25,
				.ColourOutputClamp = 26,
				.EnvmapData = 27,
				.ParallaxOccData = 28,
				.TintColor = 29,
				.LODTexParams = 30,
				.SpecularColor = 31,
				.SparkleParams = 32,
				.MultiLayerParallaxData = 33,
				.LightingEffectParams = 34,
				.IBLParams = 35,
				.LandscapeTexture1to4IsSnow = 36,
				.LandscapeTexture5to6IsSnow = 37,
				.LandscapeTexture1to4IsSpecPower = 38,
				.LandscapeTexture5to6IsSpecPower = 39,
				.SnowRimLightParameters = 40,
				.CharacterLightParams = 41,
				.PBRFlags = 44,
				.PBRParams1 = 45,
				.LandscapeTexture2PBRParams = 46,
				.LandscapeTexture3PBRParams = 47,
				.LandscapeTexture4PBRParams = 48,
				.LandscapeTexture5PBRParams = 49,
				.LandscapeTexture6PBRParams = 50,
				.PBRParams2 = 51,
				.LandscapeTexture1GlintParameters = 52,
				.LandscapeTexture2GlintParameters = 53,
				.LandscapeTexture3GlintParameters = 54,
				.LandscapeTexture4GlintParameters = 55,
				.LandscapeTexture5GlintParameters = 56,
				.LandscapeTexture6GlintParameters = 57,

				.ShadowSampleParam = 18,
				.EndSplitDistances = 19,
				.StartSplitDistances = 20,
				.DephBiasParam = 21,
				.ShadowLightParam = 22,
				.ShadowMapProj = 23,
				.InvWorldMat = 42,
				.PreviousWorldMat = 43,
			};
		}

		const int32_t NumLightNumShadowLight = 0;
		const int32_t PointLightPosition = 1;
		const int32_t PointLightColor = 2;
		const int32_t DirLightDirection = 3;
		const int32_t DirLightColor = 4;
		const int32_t DirectionalAmbient = 5;
		const int32_t AmbientSpecularTintAndFresnelPower = 6;
		const int32_t MaterialData = 7;
		const int32_t EmitColor = 8;
		const int32_t AlphaTestRef = 9;
		const int32_t ShadowLightMaskSelect = 10;
		const int32_t VPOSOffset = 11;
		const int32_t ProjectedUVParams = 12;
		const int32_t ProjectedUVParams2 = 13;
		const int32_t ProjectedUVParams3 = 14;
		const int32_t SplitDistance = 15;
		const int32_t SSRParams = 16;
		const int32_t WorldMapOverlayParametersPS = 17;
		const int32_t AmbientColor = 18;
		const int32_t FogColor = 19;
		const int32_t ColourOutputClamp = 20;
		const int32_t EnvmapData = 21;
		const int32_t ParallaxOccData = 22;
		const int32_t TintColor = 23;
		const int32_t LODTexParams = 24;
		const int32_t SpecularColor = 25;
		const int32_t SparkleParams = 26;
		const int32_t MultiLayerParallaxData = 27;
		const int32_t LightingEffectParams = 28;
		const int32_t IBLParams = 29;
		const int32_t LandscapeTexture1to4IsSnow = 30;
		const int32_t LandscapeTexture5to6IsSnow = 31;
		const int32_t LandscapeTexture1to4IsSpecPower = 32;
		const int32_t LandscapeTexture5to6IsSpecPower = 33;
		const int32_t SnowRimLightParameters = 34;
		const int32_t CharacterLightParams = 35;
		const int32_t PBRFlags = 36;
		const int32_t PBRParams1 = 37;
		const int32_t LandscapeTexture2PBRParams = 38;
		const int32_t LandscapeTexture3PBRParams = 39;
		const int32_t LandscapeTexture4PBRParams = 40;
		const int32_t LandscapeTexture5PBRParams = 41;
		const int32_t LandscapeTexture6PBRParams = 42;
		const int32_t PBRParams2 = 43;
		const int32_t LandscapeTexture1GlintParameters = 44;
		const int32_t LandscapeTexture2GlintParameters = 45;
		const int32_t LandscapeTexture3GlintParameters = 46;
		const int32_t LandscapeTexture4GlintParameters = 47;
		const int32_t LandscapeTexture5GlintParameters = 48;
		const int32_t LandscapeTexture6GlintParameters = 49;

		const int32_t ShadowSampleParam = -1;
		const int32_t EndSplitDistances = -1;
		const int32_t StartSplitDistances = -1;
		const int32_t DephBiasParam = -1;
		const int32_t ShadowLightParam = -1;
		const int32_t ShadowMapProj = -1;
		const int32_t InvWorldMat = -1;
		const int32_t PreviousWorldMat = -1;
	};

	struct GrassPS
	{
		static const GrassPS& Get()
		{
			static GrassPS instance = REL::Module::IsVR() ? GetVR() : GetFlat();
			return instance;
		}

		static GrassPS GetFlat()
		{
			return GrassPS{};
		}

		static GrassPS GetVR()
		{
			return GrassPS{};
		}

		const int32_t PBRFlags = 0;
		const int32_t PBRParams1 = 1;
		const int32_t PBRParams2 = 2;
	};

	struct EffectPS
	{
		static const EffectPS& Get()
		{
			static EffectPS instance = REL::Module::IsVR() ? GetVR() : GetFlat();
			return instance;
		}

		static EffectPS GetFlat()
		{
			return EffectPS{};
		}

		static EffectPS GetVR()
		{
			return EffectPS{};
		}

		const int32_t PropertyColor = 0;
		const int32_t AlphaTestRef = 1;
		const int32_t MembraneRimColor = 2;
		const int32_t MembraneVars = 3;
		const int32_t PLightPositionX = 4;
		const int32_t PLightPositionY = 5;
		const int32_t PLightPositionZ = 6;
		const int32_t PLightingRadiusInverseSquared = 7;
		const int32_t PLightColorR = 8;
		const int32_t PLightColorG = 9;
		const int32_t PLightColorB = 10;
		const int32_t DLightColor = 11;
		const int32_t VPOSOffset = 12;
		const int32_t CameraData = 13;
		const int32_t FilteringParam = 14;
		const int32_t BaseColor = 15;
		const int32_t BaseColorScale = 16;
		const int32_t LightingInfluence = 17;
		const int32_t ExtendedFlags = 18;
	};
}

namespace SIE
{
	enum class ShaderClass
	{
		Vertex,
		Pixel,
		Compute,
		Total,
	};

	class ShaderCompilationTask
	{
	public:
		enum Status
		{
			Pending,
			Failed,
			Completed
		};
		/// (54o) What a task of the compile queue compiles. The queue is this cache's own (CompilationSet, compilationPool, the management
		/// thread, the completed / total counts, the "Compiling Shaders" bar): every compile of the plugin is one of its tasks.
		enum class Kind : uint8_t
		{
			Engine,      // a permutation of an engine shader (Lighting, Water, Effect, ...)
			Utility,     // a feature's own shader (Util::CompileShader, PrecompileShaderVariant, AsyncComputeShader, NRD's objects, override PS)
			RayTracing,  // a D3D12 root signature or pipeline state of the ray tracer
			Count
		};
		/// (54o) The work of a task that is not an engine shader. run returns success; a caller that waits for it (RunWork) is woken by done.
		struct Work
		{
			std::function<bool()> run;
			std::string name;
			double costMs = 0.0;
			bool urgent = false;  // a caller waits for it: taken before any other queued task
			std::mutex mutex;
			std::condition_variable cv;
			bool done = false;
			bool ok = false;
		};
		ShaderCompilationTask(ShaderClass shaderClass, const RE::BSShader& shader,
			uint32_t descriptor);
		ShaderCompilationTask(Kind a_kind, std::shared_ptr<Work> a_work);
		/// Runs the task (a compile thread of the pool); false = it failed.
		bool Perform() const;

		size_t GetId() const;
		std::string GetString() const;
		/// (54o) The estimated compile time (ms): the queue takes the largest first (urgent work before everything).
		double EstimateCostMs() const;
		Kind GetKind() const { return kind; }
		bool IsUrgent() const { return work && work->urgent; }
		const std::shared_ptr<Work>& GetWork() const { return work; }

		bool operator==(const ShaderCompilationTask& other) const;

	protected:
		ShaderClass shaderClass = ShaderClass::Total;
		const RE::BSShader* shader = nullptr;
		uint32_t descriptor = 0;
		Kind kind = Kind::Engine;
		std::shared_ptr<Work> work;  // (54o) Utility / RayTracing
		uint64_t workId = 0;
	};
}

template <>
struct std::hash<SIE::ShaderCompilationTask>
{
	std::size_t operator()(const SIE::ShaderCompilationTask& task) const noexcept
	{
		return task.GetId();
	}
};

namespace SIE
{
	class CompilationSet
	{
	public:
		LARGE_INTEGER lastReset;
		LARGE_INTEGER lastCalculation;
		std::atomic<int64_t> completionTime;  // When compilation completed (QuadPart equivalent)
		LARGE_INTEGER frequency;
		LARGE_INTEGER totalTime = { 0 };

		CompilationSet()
		{
			QueryPerformanceFrequency(&frequency);
			QueryPerformanceCounter(&lastReset);
			QueryPerformanceCounter(&lastCalculation);
			completionTime.store(0, std::memory_order_relaxed);
		}

		std::optional<ShaderCompilationTask> WaitTake(std::stop_token stoken);
		void Add(const ShaderCompilationTask& task);
		/// (54o) A task that is not an engine shader (a Utility or RayTracing Kind).
		void AddWork(const ShaderCompilationTask& task);
		/// (54o) a_ok: what Perform returned (the work's own result; an engine shader is judged by its blob, as before).
		void Complete(const ShaderCompilationTask& task, bool a_ok = true);
		void Clear();
		/// (54o) A Utility / RayTracing task that ran at once on a compile thread (RunWork from a compile thread): counted as one queued and done.
		void CountInline(ShaderCompilationTask::Kind a_kind, bool a_ok);
		std::string GetHumanTime(double a_totalMs);
		double GetEta();
		std::string GetStatsString(bool a_timeOnly = false, bool a_elapsedOnly = false);
		std::atomic<uint64_t> completedTasks = 0;
		std::atomic<uint64_t> totalTasks = 0;
		std::atomic<uint64_t> failedTasks = 0;
		std::atomic<uint64_t> cacheHitTasks = 0;         // number of compiles of a previously seen shader combo
		std::atomic<uint64_t> diskHitTasks = 0;          // (44j) resolved from the per-descriptor disk cache
		std::atomic<uint64_t> compiledTasks = 0;         // (44j) actually ran the compiler
		std::atomic<uint64_t> contentStoreHitTasks = 0;  // (44j) restored from the persistent content store
		std::atomic<uint64_t> contentDedupeTasks = 0;    // (44j) shared an identical compile from this session
		// (54o) Per kind of task (the small text under the bar), and the Utility / RayTracing tasks not done yet (a Clear keeps them).
		static constexpr size_t kKinds = static_cast<size_t>(ShaderCompilationTask::Kind::Count);
		std::array<std::atomic<uint64_t>, kKinds> kindTotal{};
		std::array<std::atomic<uint64_t>, kKinds> kindDone{};
		std::array<std::atomic<uint64_t>, kKinds> kindFailed{};
		std::atomic<uint64_t> workOutstanding = 0;
		/// (54o) At most this many ray tracing pipeline states compile at once: the driver's compiles slow each other down (measured, see the
		/// b-onequeue report); the other slots take other tasks meanwhile.
		static constexpr uint32_t kMaxParallelPipelines = 4;
		std::mutex compilationMutex;

		/** @brief (46j, B0) Where one shader type's compile-run time went; times are thread time summed over workers. */
		struct TypeStats
		{
			std::atomic<uint64_t> tasks = 0;
			std::atomic<uint64_t> diskHits = 0;
			std::atomic<uint64_t> storeHits = 0;
			std::atomic<uint64_t> shared = 0;
			std::atomic<uint64_t> compiled = 0;
			std::atomic<uint64_t> diskNs = 0;        ///< disk-cache lookup, read and write
			std::atomic<uint64_t> preprocessNs = 0;  ///< source read, D3DPreprocess and key hashing
			std::atomic<uint64_t> waitNs = 0;        ///< waiting on an identical compile from this session
			std::atomic<uint64_t> storeNs = 0;       ///< content-store lookup and write
			std::atomic<uint64_t> compileNs = 0;     ///< D3DCompile and stripping
			void Reset();
		};
		std::array<TypeStats, static_cast<size_t>(RE::BSShader::Type::Total)> typeStats;

	private:
		std::unordered_set<ShaderCompilationTask> availableTasks;
		std::unordered_set<ShaderCompilationTask> tasksInProgress;
		std::unordered_set<ShaderCompilationTask> processedTasks;  // completed or failed
		std::condition_variable_any conditionVariable;
		uint32_t rayTracingInProgress = 0;  // (54o) under compilationMutex
		/// (54o) Under compilationMutex: the available tasks by priority (urgent first, then the largest estimated cost); the ray tracing pipeline
		/// states in their own index (taken only below kMaxParallelPipelines). PickLocked: the index to take the next task from, or null.
		using Order = std::multimap<double, ShaderCompilationTask, std::greater<double>>;
		Order order;
		Order rayTracingOrder;
		void IndexLocked(const ShaderCompilationTask& task);
		Order* PickLocked();
	};

	struct ShaderCacheResult
	{
		ID3DBlob* blob;
		ShaderCompilationTask::Status status;
		system_clock::time_point compileTime = system_clock::now();
	};

	namespace SShaderCache
	{
		/** @brief Reads a cached blob, deleting the file and returning null when it is unreadable or not intact DXBC. */
		winrt::com_ptr<ID3DBlob> ReadIntactBlob(const std::wstring& diskPath);

		/** @brief Writes through a unique sibling temp file and a rename, so a crash mid-write cannot leave a torn blob at diskPath. */
		bool WriteBlobAtomic(const std::wstring& diskPath, ID3DBlob* blob);

		/** @brief (V0) A CompileShader cache hit could not renew its entry's time: this session is not counted as a complete start. */
		void NoteCompileShaderRenewFailed();

		/** @brief (46j) The disk-cache file of one shader: its descriptor plus a hash of its compile inputs (defines, flags, compiler). */
		std::wstring GetDiskCachePath(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor);
	}

	class UpdateListener;

	class ShaderCache
	{
	public:
		static ShaderCache& Instance()
		{
			static ShaderCache instance;
			return instance;
		}

		inline static bool IsSupportedShader(const RE::BSShader::Type type)
		{
			if (!REL::Module::IsVR())
				return type == RE::BSShader::Type::Lighting ||
				       type == RE::BSShader::Type::BloodSplatter ||
				       type == RE::BSShader::Type::DistantTree ||
				       type == RE::BSShader::Type::Sky ||
				       type == RE::BSShader::Type::Grass ||
				       type == RE::BSShader::Type::Particle ||
				       type == RE::BSShader::Type::Water ||
				       type == RE::BSShader::Type::Effect ||
				       type == RE::BSShader::Type::Utility ||
				       type == RE::BSShader::Type::ImageSpace;
			return type == RE::BSShader::Type::Lighting ||
			       type == RE::BSShader::Type::BloodSplatter ||
			       type == RE::BSShader::Type::DistantTree ||
			       type == RE::BSShader::Type::Sky ||
			       type == RE::BSShader::Type::Grass ||
			       type == RE::BSShader::Type::Particle ||
			       type == RE::BSShader::Type::Water ||
			       type == RE::BSShader::Type::Effect ||
			       type == RE::BSShader::Type::Utility ||
			       type == RE::BSShader::Type::ImageSpace;
		}

		inline static bool IsSupportedShader(const RE::BSShader& shader)
		{
			return IsSupportedShader(shader.shaderType.get());
		}

		inline static bool IsShaderSourceAvailable(const RE::BSShader& shader);

		bool IsCompiling();
		/// (54o) The one compile queue's entry for compile work that is not an engine shader (a feature's own shaders, the ray tracer's root
		/// signatures and pipeline states): a task of this cache's queue, on its compile threads, in its counts and its progress bar.
		void SubmitWork(ShaderCompilationTask::Kind a_kind, std::string a_name, double a_costMs, std::function<bool()> a_run);
		/// (54o) Same, and the caller waits for it (it is taken before every other queued task); on a compile thread it runs at once.
		bool RunWork(ShaderCompilationTask::Kind a_kind, std::string a_name, std::function<bool()> a_run);
		/// (54o) The waiting rule of the game start (the kDataLoaded handler), also behind a loading screen: while anything is compiling,
		/// unless the skip key was pressed (backgroundCompilation; the key is read here too: a wait on the main thread stops the game's own
		/// input handling). Returns the ms waited.
		double WaitForCompilation(const char* a_what);
		/// (54o) The calling thread is one of the compile threads.
		static bool OnCompileThread();
		uint64_t GetKindTotal(ShaderCompilationTask::Kind a_kind) { return compilationSet.kindTotal[static_cast<size_t>(a_kind)]; }
		uint64_t GetKindDone(ShaderCompilationTask::Kind a_kind) { return compilationSet.kindDone[static_cast<size_t>(a_kind)]; }
		uint64_t GetKindFailed(ShaderCompilationTask::Kind a_kind) { return compilationSet.kindFailed[static_cast<size_t>(a_kind)]; }
		bool IsEnabled() const;
		void SetEnabled(bool value);
		bool IsDump() const;
		void SetDump(bool value);

		bool IsDiskCache() const;
		void SetDiskCache(bool value);
		/**
		 * @brief Deletes the on-disk shader cache directory.
		 * @param a_keepContentStore Keep the persistent content store, whose blobs stay valid because they are keyed by their own inputs.
		 */
		void DeleteDiskCache(bool a_keepContentStore = false);
		/**
		 * @brief Validates the disk cache and writes Info.ini at once, so an interrupted first compile keeps its progress.
		 * (46j) A cache-version or installed-feature change drops every shader type; otherwise each type directory is
		 * kept or dropped on its own by comparing the include closures of the sources it was built from.
		 */
		void ValidateDiskCache();
		void WriteDiskCacheInfo();
		/**
		 * @brief (V0) Counts this session as a complete start for the CompileShader retention rule (Util::CompileShaderRetention), once the
		 * game-start compile ran to the end; a skipped or unfinished compile is logged and not counted.
		 */
		void RecordCompleteStart();

		/** @brief (44j) Deletes every blob in the persistent content store, whether or not the setting is on. */
		void ClearContentStore();
		/** @brief (44j) Applies the store size limit now, evicting least recently used blobs if it was lowered. */
		void ApplyContentStoreLimit();
		/** @brief (44j) Where the persistent content store lives and how much it holds. */
		struct ContentStoreUsage
		{
			std::string path;  ///< Absolute, UTF-8
			uint64_t blobs = 0;
			uint64_t bytes = 0;
			uint64_t maxBytes = 0;
		};
		/** @brief (44j) Measures the content store on disk; walks the directory, so call it off the frame. */
		ContentStoreUsage GetContentStoreUsage();
		uint64_t GetContentStoreHitTasks();
		void IncContentStoreHitTasks();
		void IncContentDedupeTasks();
		void IncDiskHitTasks();
		void IncCompiledTasks();
		/** @brief (46j, B0) Per-shader-type counters and timings of the current compile run. */
		CompilationSet::TypeStats& GetTypeStats(RE::BSShader::Type a_type);

		/** @brief (44j) Default compile threads: all logical cores minus 2 (minus 1 on <= 8 threads). */
		static int32_t GetDefaultCompilationThreadCount()
		{
			const auto threadCount = static_cast<int32_t>(std::thread::hardware_concurrency());
			return std::max(threadCount - (threadCount <= 8 ? 1 : 2), 1);
		}
		/** @brief The default before 44j, max(hw-4, hw*3/4); a saved value equal to it is treated as "never changed". */
		static int32_t GetLegacyDefaultCompilationThreadCount()
		{
			const auto threadCount = static_cast<int32_t>(std::thread::hardware_concurrency());
			return std::max({ threadCount - 4, threadCount * 3 / 4, 1 });
		}
		bool UseFileWatcher() const;
		void SetFileWatcher(bool value);

		void StartFileWatcher();
		void StopFileWatcher();

		/**
		 * @brief Updates the shader modification time for the given shader type.
		 *
		 * This function checks if the shader's file modification time has changed or
		 * forces an update based on the a_forceUpdate flag. If the file does not exist,
		 * or the shader type is invalid, the update is skipped.
		 *
		 * @param a_type The shader type as a string (case insensitive).
		 * @param a_forceUpdate If true, forces an update regardless of the actual file modification time.
		 * @return true if the shader modification time was updated, false otherwise.
		 */
		bool UpdateShaderModifiedTime(const std::string& a_type, boolean a_forceUpdate = false);
		/**
		 * @brief Checks if the shader has been modified since the given time.
		 *
		 * This function compares the shader's last modification time against the provided
		 * time point to determine if it has been updated.
		 *
		 * @param a_type The shader type as a string (case insensitive).
		 * @param a_current The time point to compare against.
		 * @return true if the shader has been modified after the given time point, false otherwise.
		 */
		bool ShaderModifiedSince(const std::string& a_type, system_clock::time_point a_current);

		void Clear();
		void Clear(RE::BSShader::Type a_type);
		/**
   		* @brief Clears and marks shaders for recompilation based on the given path.
 		*
 		* This function looks up the provided `a_path` in the `hlslToShaderMap`.
		* If the path exists in the map, it iterates through all the shader entries associated
		* with that path, clears the shaders, and marks them for recompilation by updating their
		* modified times, and logs the operation.
		*
		* @param a_path The file path associated with the shaders to be marked for recompilation.
		*
		* @returns bool whether a shader was found in the `hlslToShaderMap`
		*
		* @note The function assumes that `a_path` corresponds to shaders stored in `hlslToShaderMap`.
		* If the path is not found in the map, the function does nothing. Also, only files compiled
		* during session will be identified. Disk cached shaders will not be cleared and a further
		* cache clear may be necessary.
		*
		* @threadsafe The function locks the internal map (`mapMutex`) to ensure thread safety when
		* accessing or modifying shared shader map data.
		*/
		bool Clear(const std::string& a_path);

		/** @param a_diskPath (46j) The shader's disk-cache file, recorded so a source edit can delete it; empty when not disk cached. */
		bool AddCompletedShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor, ID3DBlob* a_blob, const std::wstring& a_diskPath = {});
		ID3DBlob* GetCompletedShader(const std::string& a_key);
		ID3DBlob* GetCompletedShader(const SIE::ShaderCompilationTask& a_task);
		ID3DBlob* GetCompletedShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor);
		ShaderCompilationTask::Status GetShaderStatus(const std::string& a_key);
		std::string GetShaderStatsString(bool a_timeOnly = false, bool a_elapsedOnly = false);

		RE::BSGraphics::VertexShader* GetVertexShader(const RE::BSShader& shader, uint32_t descriptor);
		RE::BSGraphics::PixelShader* GetPixelShader(const RE::BSShader& shader,
			uint32_t descriptor);
		RE::BSGraphics::ComputeShader* GetComputeShader(const RE::BSShader& shader,
			uint32_t descriptor);

		RE::BSGraphics::VertexShader* MakeAndAddVertexShader(const RE::BSShader& shader,
			uint32_t descriptor);
		RE::BSGraphics::PixelShader* MakeAndAddPixelShader(const RE::BSShader& shader,
			uint32_t descriptor);
		RE::BSGraphics::ComputeShader* MakeAndAddComputeShader(const RE::BSShader& shader,
			uint32_t descriptor);

		static std::string GetDefinesString(const RE::BSShader& shader, uint32_t descriptor);

		uint64_t GetCachedHitTasks();
		uint64_t GetCompletedTasks();
		uint64_t GetFailedTasks();
		uint64_t GetTotalTasks();
		void IncCacheHitTasks();
		void ToggleErrorMessages();
		void DisableShaderBlocking();
		void IterateShaderBlock(bool a_forward = true);
		bool IsHideErrors();

		/**
		 * @brief Clears all shaders of a specific type from the shader map.
		 *
		 * This function removes all shaders of the specified type (`RE::BSShader::Type`) from the shader map.
		 *
		 * @param a_type The shader type (e.g., Grass, Sky, Water) to be cleared from the map.
		 */
		void ClearShaderMap(RE::BSShader::Type a_type);
		void InsertModifiedShaderMap(const std::string& a_shader, std::chrono::time_point<std::chrono::system_clock> a_time);
		std::chrono::time_point<std::chrono::system_clock> GetModifiedShaderMapTime(const std::string& a_shader);

		// (44j) The management loop runs on its own thread (managementJthread), so every pool slot up to
		// compilationThreadCount is a compile. The pool keeps one thread per logical core (the slider maximum).
		int32_t compilationThreadCount = GetDefaultCompilationThreadCount();
		int32_t backgroundCompilationThreadCount = std::max(static_cast<int32_t>(std::thread::hardware_concurrency()) / 2, 1);
		BS::thread_pool compilationPool{};
		std::jthread managementJthread;  // (44j) dedicated thread for ManageCompilationSet (not a pool slot)
		bool backgroundCompilation = false;
		bool menuLoaded = false;

		enum class LightingShaderTechniques
		{
			None = 0,
			Envmap = 1,
			Glowmap = 2,
			Parallax = 3,
			Facegen = 4,
			FacegenRGBTint = 5,
			Hair = 6,
			ParallaxOcc = 7,
			MTLand = 8,
			LODLand = 9,
			Snow = 10,  // unused
			MultilayerParallax = 11,
			TreeAnim = 12,
			LODObjects = 13,
			MultiIndexSparkle = 14,
			LODObjectHD = 15,
			Eye = 16,
			Cloud = 17,  // unused
			LODLandNoise = 18,
			MTLandLODBlend = 19,
		};

		enum class LightingShaderFlags
		{
			VC = 1 << 0,
			Skinned = 1 << 1,
			ModelSpaceNormals = 1 << 2,
			// flags 3 to 8 are unused by vanilla
			// Community Shaders start
			TruePbr = 1 << 3,
			Deferred = 1 << 4,
			LandscapeSeams = 1 << 5,  // (49d) MTLand / MTLandLODBlend pixel shaders only; set by TruePBR's GetRenderPasses
			// Community Shaders end
			Specular = 1 << 9,
			SoftLighting = 1 << 10,
			RimLighting = 1 << 11,
			BackLighting = 1 << 12,
			ShadowDir = 1 << 13,
			DefShadow = 1 << 14,
			ProjectedUV = 1 << 15,
			AnisoLighting = 1 << 16,  // Reused for glint with PBR
			AmbientSpecular = 1 << 17,
			WorldMap = 1 << 18,
			BaseObjectIsSnow = 1 << 19,
			DoAlphaTest = 1 << 20,
			Snow = 1 << 21,
			CharacterLight = 1 << 22,
			AdditionalAlphaMask = 1 << 23
		};

		enum class BloodSplatterShaderTechniques
		{
			Splatter = 0,
			Flare = 1,
		};

		enum class DistantTreeShaderTechniques
		{
			DistantTreeBlock = 0,
			Depth = 1,
		};

		enum class DistantTreeShaderFlags
		{
			Deferred = 1 << 8,
			AlphaTest = 1 << 16,
		};

		enum class SkyShaderTechniques
		{
			SunOcclude = 0,
			SunGlare = 1,
			MoonAndStarsMask = 2,
			Stars = 3,
			Clouds = 4,
			CloudsLerp = 5,
			CloudsFade = 6,
			Texture = 7,
			Sky = 8,
		};

		/** @brief (48n) Sky descriptor flags above the technique. Bit 8 is the deferred pass (pixel descriptor only). */
		enum class SkyShaderFlags
		{
			CloudShadowsCapture = 1 << 9,  ///< CloudShadows' main-view capture vertex shader (CLOUD_SHADOWS_CAPTURE)
		};

		enum class GrassShaderTechniques
		{
			RenderDepth = 8,
			TruePbr = 9,
		};

		enum class GrassShaderFlags
		{
			AlphaTest = 0x10000,
			// Community Shaders only, never set by the engine: selects the GRASS_OPTIMIZATIONS permutation,
			// which Grass Optimizations binds around its own indirect draws.
			Optimized = 0x40000000,
		};

		enum class ParticleShaderTechniques
		{
			Particles = 0,
			ParticlesGryColor = 1,
			ParticlesGryAlpha = 2,
			ParticlesGryColorAlpha = 3,
			EnvCubeSnow = 4,
			EnvCubeRain = 5,
		};

		enum class WaterShaderTechniques
		{
			Underwater = 8,
			Lod = 9,
			Stencil = 10,
			Simple = 11,
		};

		enum class WaterShaderFlags
		{
			Vc = 1 << 0,
			NormalTexCoord = 1 << 1,
			Reflections = 1 << 2,
			Refractions = 1 << 3,
			Depth = 1 << 4,
			Interior = 1 << 5,
			Wading = 1 << 6,
			VertexAlphaDepth = 1 << 7,
			Cubemap = 1 << 8,
			Flowmap = 1 << 9,
			BlendNormals = 1 << 10,
		};

		enum class EffectShaderFlags
		{
			Vc = 1 << 0,
			TexCoord = 1 << 1,
			TexCoordIndex = 1 << 2,
			Skinned = 1 << 3,
			Normals = 1 << 4,
			BinormalTangent = 1 << 5,
			Texture = 1 << 6,
			IndexedTexture = 1 << 7,
			Falloff = 1 << 8,
			AddBlend = 1 << 10,
			MultBlend = 1 << 11,
			Particles = 1 << 12,
			StripParticles = 1 << 13,
			Blood = 1 << 14,
			Membrane = 1 << 15,
			Lighting = 1 << 16,
			ProjectedUv = 1 << 17,
			Soft = 1 << 18,
			GrayscaleToColor = 1 << 19,
			GrayscaleToAlpha = 1 << 20,
			IgnoreTexAlpha = 1 << 21,
			MultBlendDecal = 1 << 22,
			AlphaTest = 1 << 23,
			SkyObject = 1 << 24,
			MsnSpuSkinned = 1 << 25,
			MotionVectorsNormals = 1 << 26,
			Deferred = 1 << 27
		};

		enum class UtilityShaderFlags : uint64_t
		{
			Vc = 1 << 0,
			Texture = 1 << 1,
			Skinned = 1 << 2,
			Normals = 1 << 3,
			BinormalTangent = 1 << 4,
			AlphaTest = 1 << 7,
			LodLandscape = 1 << 8,
			RenderNormal = 1 << 9,
			RenderNormalFalloff = 1 << 10,
			RenderNormalClamp = 1 << 11,
			RenderNormalClear = 1 << 12,
			RenderDepth = 1 << 13,
			RenderShadowmap = 1 << 14,
			RenderShadowmapClamped = 1 << 15,
			GrayscaleToAlpha = 1 << 15,
			RenderShadowmapPb = 1 << 16,
			AdditionalAlphaMask = 1 << 16,
			DepthWriteDecals = 1 << 17,
			DebugShadowSplit = 1 << 18,
			DebugColor = 1 << 19,
			GrayscaleMask = 1 << 20,
			RenderShadowmask = 1 << 21,
			RenderShadowmaskSpot = 1 << 22,
			RenderShadowmaskPb = 1 << 23,
			RenderShadowmaskDpb = 1 << 24,
			RenderBaseTexture = 1 << 25,
			TreeAnim = 1 << 26,
			LodObject = 1 << 27,
			LocalMapFogOfWar = 1 << 28,
			OpaqueEffect = 1 << 29,
		};

		// Shader blocking data for developer mode
		int blockedKeyIndex = -1;  // index in shaderMap; negative value indicates disabled
		std::string blockedKey = "";
		std::vector<uint32_t> blockedIDs;  // more than one descriptor could be blocked based on shader hash

		// Active shader tracking for developer mode
		struct ActiveShaderInfo
		{
			std::string key;
			RE::BSShader::Type shaderType;
			ShaderClass shaderClass;
			uint32_t descriptor;
			std::wstring diskPath;
			uint32_t drawCalls = 0;
			bool isActive = false;  // Used in current/recent frames
			std::chrono::steady_clock::time_point lastUsed;

			bool operator<(const ActiveShaderInfo& other) const
			{
				return key < other.key;
			}
		};

		ankerl::unordered_dense::map<std::string, ActiveShaderInfo> activeShaders;
		mutable std::mutex activeShadersMutex;

		void TrackActiveShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor);
		void ResetFrameShaderTracking();
		std::vector<ActiveShaderInfo> GetActiveShaders() const;

		HANDLE managementThread = nullptr;

	private:
		struct hlslRecord
		{
			std::string key;
			RE::BSShader::Type type;
			std::uint32_t descriptor;
			SIE::ShaderClass shaderClass;
			std::wstring diskPath;

			bool operator<(const hlslRecord& other) const
			{
				return key < other.key;
			}
		};
		ShaderCache();
		void ManageCompilationSet(std::stop_token stoken);
		void ProcessCompilationSet(std::stop_token stoken, SIE::ShaderCompilationTask task);

		~ShaderCache();

		template <typename ShaderType>
		using ShaderMapArray = std::array<
			ankerl::unordered_dense::map<uint32_t, std::unique_ptr<ShaderType>>,
			RE::BSShader::Type::Total>;

		ShaderMapArray<RE::BSGraphics::VertexShader> vertexShaders;
		ShaderMapArray<RE::BSGraphics::PixelShader> pixelShaders;
		ShaderMapArray<RE::BSGraphics::ComputeShader> computeShaders;

		bool isEnabled = true;
		bool isDiskCache = true;
		bool isDump = false;
		bool hideError = false;
		bool useFileWatcher = false;

		std::stop_source ssource;
		std::mutex vertexShadersMutex;
		std::mutex pixelShadersMutex;
		std::mutex computeShadersMutex;
		CompilationSet compilationSet;
		ankerl::unordered_dense::map<std::string, ShaderCacheResult> shaderMap{};
		std::mutex mapMutex;                                                                      // guard for shaderMap
		ankerl::unordered_dense::map<std::string, system_clock::time_point> modifiedShaderMap{};  // hashmap when a shader source file last modified
		std::mutex modifiedMapMutex;                                                              // guard for modifiedShaderMap
		ankerl::unordered_dense::map<std::string, std::set<hlslRecord>> hlslToShaderMap{};        // hashmap linking specific hlsl files to shader keys in shaderMap
		std::mutex hlslMapMutex;                                                                  // guard for hlslToShaderMap

		// efsw file watcher
		efsw::FileWatcher* fileWatcher = nullptr;
		efsw::WatchID watchID;
		UpdateListener* listener = nullptr;
	};

	// Inherits from the abstract listener class, and implements the the file action handler
	class UpdateListener : public efsw::FileWatchListener
	{
	public:
		/**
		 * @brief Updates the shader cache for a specific file path and determines whether to clear the cache.
		 *
		 * This function checks if the given file exists and is a shader file (with the ".hlsl" extension).
		 * It then updates the cache with the modified time for the shader file and marks shaders for recompilation
		 * based on the given path. If a specific shader is not found in the cache, it may trigger a cache clear.
		 *
		 * @param filePath The path of the shader file to update.
		 * @param cache Reference to the shader cache to update.
		 * @param clearCache A boolean flag indicating whether the entire cache should be cleared.
		 * @param fileDone A boolean flag that signals whether the update process is done for the current file.
		 *
		 * @note The function only processes files with an ".hlsl" extension and ignores directories.
		 * It assumes case-insensitive handling for shader types and extensions.
		 *
		 * @return Void. Updates internal state and modifies `clearCache` and `fileDone` by reference.
		 */
		void UpdateCache(const std::filesystem::path& filePath, SIE::ShaderCache* cache, bool& clearCache, bool& retFlag);
		void processQueue();
		void handleFileAction(efsw::WatchID, const std::string& dir, const std::string& filename, efsw::Action action, std::string) override;

	private:
		struct fileAction
		{
			efsw::WatchID watchID;
			std::string dir;
			std::string filename;
			efsw::Action action;
			std::string oldFilename;
		};
		std::mutex actionMutex;
		std::vector<fileAction> queue{};
		size_t lastQueueSize = queue.size();
	};
}
