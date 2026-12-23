// (S3.1b C11, tools\screfrender\s31b-definitions.md B1 / B3, amendment 2 = B8) The light-input recording, Selector subset: writer and reader
// (LightRec.h).
#include "LightRec.h"

#include "BuildLabel.h"
#include "PointLights.h"

#include <cstddef>
#include <cstring>
#include <format>
#include <fstream>
#include <type_traits>

namespace RayTracingLightRec
{
	using json = nlohmann::json;

	static_assert(std::is_trivially_copyable_v<P::LightIn>, "LightIn is recorded as raw bytes");
	static_assert(std::is_trivially_copyable_v<P::RoomBox>, "RoomBox is recorded as raw bytes");
	static_assert(std::is_trivially_copyable_v<P::Config>, "Config is recorded as raw bytes (its pointer members patched on read)");
	static_assert(std::is_trivially_copyable_v<P::GpuSource>, "GpuSource is recorded as raw bytes");
	static_assert(std::is_trivially_copyable_v<P::MaskEntry>, "MaskEntry is recorded as raw bytes");
	static_assert(std::is_trivially_copyable_v<P::Stats>, "Stats is recorded as raw bytes");
	static_assert(std::is_trivially_copyable_v<P::Reach>, "Reach is recorded as raw bytes");
	// (B8.B2) Config is recorded raw; its pointer members -- forced, owners, reachPoint -- are recorded by value (what they point at) and
	// repointed by the replay at its own copies. A member added to Config fails this check: if it is a pointer (or holds one), record what it
	// points at in BeforeSelect / Read and repoint it in tools\screplay\selector_replay.cpp; then update the size.
	static_assert(sizeof(P::Config) == 136, "Config changed: serialise any pointer member (see above), then update this size");
	static_assert(offsetof(P::Config, forced) < sizeof(P::Config) && offsetof(P::Config, owners) < sizeof(P::Config) && offsetof(P::Config, reachPoint) < sizeof(P::Config));

	namespace
	{
		struct Buf
		{
			std::vector<std::uint8_t>& out;
			void Raw(const void* a_data, std::size_t a_size)
			{
				const auto* p = static_cast<const std::uint8_t*>(a_data);
				out.insert(out.end(), p, p + a_size);
			}
			template <class T>
			void Pod(const T& a_value)
			{
				static_assert(std::is_trivially_copyable_v<T>);
				if constexpr (std::is_class_v<T>) {
					// (54k) The members only: padding bytes hold whatever the game's memory held before; written as zero.
					alignas(T) std::uint8_t bytes[sizeof(T)];
					std::memcpy(bytes, &a_value, sizeof(T));
					__builtin_zero_non_value_bits(reinterpret_cast<T*>(bytes));
					Raw(bytes, sizeof(T));
				} else
					Raw(&a_value, sizeof(T));
			}
			void Ptr(const void* a_pointer) { Pod(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_pointer))); }
		};

		struct Cur
		{
			const std::uint8_t* p;
			const std::uint8_t* end;
			bool ok = true;
			void Raw(void* o_data, std::size_t a_size)
			{
				if (!ok || static_cast<std::size_t>(end - p) < a_size) {
					ok = false;
					std::memset(o_data, 0, a_size);
					return;
				}
				std::memcpy(o_data, p, a_size);
				p += a_size;
			}
			template <class T>
			void Pod(T& o_value)
			{
				static_assert(std::is_trivially_copyable_v<T>);
				Raw(&o_value, sizeof(T));
			}
			template <class T>
			T Get()
			{
				T v{};
				Pod(v);
				return v;
			}
			template <class Q>
			void Ptr(Q*& o_pointer)
			{
				o_pointer = reinterpret_cast<Q*>(static_cast<std::uintptr_t>(Get<std::uint64_t>()));
			}
			/// A count that must fit in what is left (a_unit bytes each).
			std::uint64_t Count(std::size_t a_unit)
			{
				const auto n = Get<std::uint64_t>();
				if (ok && a_unit > 0 && n > static_cast<std::uint64_t>(end - p) / a_unit)
					ok = false;
				return ok ? n : 0;
			}
		};

		constexpr char kTagHeader[8] = { 'h', 'e', 'a', 'd', 'e', 'r', 0, 0 };
		constexpr char kTagStart[8] = { 's', 't', 'a', 'r', 't', 0, 0, 0 };
		constexpr char kTagReset[8] = { 'r', 'e', 's', 'e', 't', 0, 0, 0 };
		constexpr char kTagFrame[8] = { 'f', 'r', 'a', 'm', 'e', 0, 0, 0 };
		constexpr char kTagMirror[8] = { 'm', 'i', 'r', 'r', 'o', 'r', 0, 0 };  // formats 2 and 3 only (skipped)
		constexpr char kTagEnd[8] = { 'e', 'n', 'd', 0, 0, 0, 0, 0 };

		/// (B8.SF3) The struct sizes the format depends on, in the header's order.
		struct SizeEntry
		{
			const char* name;
			std::uint32_t size;
		};
		constexpr SizeEntry kSizes[] = { { "Config", sizeof(P::Config) }, { "LightIn", sizeof(P::LightIn) }, { "RoomBox", sizeof(P::RoomBox) },
			{ "GpuSource", sizeof(P::GpuSource) }, { "MaskEntry", sizeof(P::MaskEntry) }, { "Stats", sizeof(P::Stats) }, { "Reach", sizeof(P::Reach) } };

		std::string BuildText() { return std::format("{} (LightRec.cpp compiled {} {})", BuildLabel::kBuild, __DATE__, __TIME__); }

		struct State
		{
			std::ofstream out;
			std::filesystem::path folder;
			bool active = false;
			bool finished = false;
			bool startDone = false;
			bool full = false;  // a_maxFrames reached: no more frames; closes at the next End or Select
			std::uint32_t maxFrames = 0;
			std::uint32_t frames = 0;
			std::uint64_t bytes = 0;
			std::uint64_t lightsTotal = 0;
			std::uint32_t oldClassifyFrames = 0;
			std::uint32_t resetSerial = 0;  // the Selector's reset serial at the last recorded point
			std::uint32_t resetsRecorded = 0;
			std::string error;
			// The frame being recorded: its inputs (BeforeSelect) until its outputs (AfterSelect).
			std::vector<std::uint8_t> pending;
			bool pendingOpen = false;
			std::vector<std::int64_t> qpc;
			std::int64_t (*qpcSource)() = nullptr;
		};
		State& S()
		{
			static State s;
			return s;
		}

		void WriteRecord(const char (&a_tag)[8], const std::vector<std::uint8_t>& a_payload)
		{
			auto& s = S();
			if (!s.error.empty())
				return;
			const std::uint64_t size = a_payload.size();
			s.out.write(a_tag, 8);
			s.out.write(reinterpret_cast<const char*>(&size), sizeof(size));
			s.out.write(reinterpret_cast<const char*>(a_payload.data()), static_cast<std::streamsize>(a_payload.size()));
			if (s.out.fail())
				s.error = "lightrec\\frames.bin: write failed (disk full?)";
			s.bytes += 16 + size;
		}

		void WriteBlob(const char (&a_tag)[8], const P::Selector& a_selector)
		{
			std::vector<std::uint8_t> blob;
			json layout;
			a_selector.StateBlob(blob, layout);
			WriteRecord(a_tag, blob);
		}

		/// (B8.SF1) The selection resets since the last recorded point, as one `reset` record (none when there were none).
		void WriteResets(const P::Selector& a_selector)
		{
			auto& s = S();
			const std::uint32_t now = a_selector.ResetSerial();
			const std::uint32_t n = now - s.resetSerial;
			if (n == 0)
				return;
			if (n > 16) {
				if (s.error.empty())
					s.error = std::format("{} selection resets between two recorded selections (16 can be replayed): the selection was reset repeatedly during the recording", n);
				return;
			}
			std::vector<std::uint8_t> payload;
			Buf b{ payload };
			b.Pod(n);
			for (std::uint32_t i = s.resetSerial; i != now; ++i)
				b.Pod(a_selector.ResetKind(i));
			WriteRecord(kTagReset, payload);
			s.resetSerial = now;
			s.resetsRecorded += n;
		}

		std::int64_t RecordingQpc()
		{
			auto& s = S();
			const std::int64_t v = s.qpcSource ? s.qpcSource() : 0;
			s.qpc.push_back(v);
			return v;
		}

		void Close()
		{
			auto& s = S();
			s.out.close();
			json sizes = json::object();
			for (const auto& e : kSizes)
				sizes[e.name] = e.size;
			const json layout{ { "format", "cs-lightrec (S3.1b, tools\\screfrender\\s31b-definitions.md B1, amendment 2 = B8)" }, { "version", kFormatVersion },
				{ "build", BuildText() },
				{ "records", "each: tag 8 bytes ('header', 'start', 'reset', 'frame', 'end'), u64 payload bytes, payload; little-endian" },
				{ "header", "u32 format version, u32 n + n u32 struct sizes (Config, LightIn, RoomBox, GpuSource, MaskEntry, Stats, Reach), u32 length + build text" },
				{ "start / end", "the Selector state blob v3 (Selector::StateBlob) before the first / after the last recorded Select" },
				{ "reset", "u32 n + n u8 kinds (1 Clear, 2 ForgetHistory), in call order, before the next frame record (or end)" },
				{ "frame",
					"frame u32, camera 3xf64, viewProj 16xf32, rect 4xf32; Config raw (sizeof below), forced: u8 set + u64 n + n ptr, owners: u8 set + u64 n + n (ptr u64, "
					"u32), reachPoint: u8 set + 3xf64; FrameIn: sceneReady, listOk, keepSlotlessLit, oldClassify u8 each, classifyBudget u32, player ptr, "
					"msPerTick f64, u64 n + n LightIn raw, u64 n + n RoomBox raw; u64 n + n QPC i64 (every value Select read, in order); u64 outputs bytes + "
					"PutOutputs (scan u32, GpuSource[64] raw, tags u64 n + (ptr, u32), mask entries u64 n + raw, motion 64 u8, beams 64 ptr, fill 64 u8, emitterSlots "
					"u64, decisions u64 n + (ptr, u16), Stats raw, reach u64 n + Reach raw, asks: classify u64 n + (ptr, f32))" },
				{ "sizeof", sizes }, { "frames", s.frames }, { "lights", s.lightsTotal }, { "oldClassifyFrames", s.oldClassifyFrames },
				{ "resets", s.resetsRecorded }, { "bytes", s.bytes }, { "error", s.error } };
			std::ofstream out(s.folder / "lightrec" / "layout.json", std::ios::trunc);
			out << layout.dump(1);
			out.close();
			if (out.fail() && s.error.empty())
				s.error = "lightrec\\layout.json not written";
			s.active = false;
			s.finished = true;
			s.pendingOpen = false;
			s.qpcSource = nullptr;
		}

		/// The bytes of a format 2 / 3 recording's outputs up to the end of asks.classify, PutOutputs' last section (after it those formats hold the
		/// history asks, u64 n + (ptr, ptr, u32, ptr), and the presence asks, u64 n + ptr, to the last byte). 0: the sections do not add up.
		std::size_t OutputsWithoutOldAsks(const std::vector<std::uint8_t>& a_outputs)
		{
			Cur c{ a_outputs.data(), a_outputs.data() + a_outputs.size() };
			const auto skip = [&](std::uint64_t a_bytes) {
				if (!c.ok || static_cast<std::uint64_t>(c.end - c.p) < a_bytes)
					c.ok = false;
				else
					c.p += a_bytes;
			};
			const auto list = [&](std::size_t a_unit) { skip(c.Count(a_unit) * a_unit); };
			skip(sizeof(std::uint32_t) + sizeof(P::GpuSource) * P::kMaxSources);                                            // scan, sources
			list(sizeof(std::uint64_t) + sizeof(std::uint32_t));                                                            // tags
			list(sizeof(P::MaskEntry));                                                                                     // maskEntries
			skip(P::kMaxSources + sizeof(std::uint64_t) * P::kMaxSources + P::kMaxSources + sizeof(std::uint64_t));         // motion, beams, fill, emitterSlots
			list(sizeof(std::uint64_t) + sizeof(std::uint16_t));                                                            // decisions
			skip(sizeof(P::Stats));                                                                                         // stats
			list(sizeof(P::Reach));                                                                                         // reach
			list(sizeof(std::uint64_t) + sizeof(float));                                                                    // asks.classify
			const auto kept = static_cast<std::size_t>(c.p - a_outputs.data());
			list(3 * sizeof(std::uint64_t) + sizeof(std::uint32_t));  // the history asks
			list(sizeof(std::uint64_t));                              // the presence asks
			return c.ok && c.p == c.end ? kept : 0;
		}
	}

	bool Begin(const std::filesystem::path& a_folder, std::uint32_t a_maxFrames, std::string& o_error)
	{
		auto& s = S();
		if (s.active)
			Close();
		s = State{};
		s.folder = a_folder;
		s.maxFrames = a_maxFrames;
		std::error_code ec;
		std::filesystem::create_directories(a_folder / "lightrec", ec);
		if (ec) {
			o_error = "lightrec: " + ec.message();
			return false;
		}
		s.out.open(a_folder / "lightrec" / "frames.bin", std::ios::binary | std::ios::trunc);
		if (!s.out.is_open()) {
			o_error = "lightrec\\frames.bin could not be opened";
			return false;
		}
		s.active = true;
		// (B8.SF3) The header: format version, struct sizes, build.
		std::vector<std::uint8_t> header;
		Buf b{ header };
		b.Pod(kFormatVersion);
		b.Pod(static_cast<std::uint32_t>(std::size(kSizes)));
		for (const auto& e : kSizes)
			b.Pod(e.size);
		const std::string build = BuildText();
		b.Pod(static_cast<std::uint32_t>(build.size()));
		b.Raw(build.data(), build.size());
		WriteRecord(kTagHeader, header);
		if (!s.error.empty()) {
			o_error = s.error;
			s.out.close();
			s.active = false;
			return false;
		}
		return true;
	}

	void End(const P::Selector* a_selector)
	{
		auto& s = S();
		if (!s.active)
			return;
		if (a_selector && s.startDone) {
			WriteResets(*a_selector);
			WriteBlob(kTagEnd, *a_selector);
		}
		Close();
	}

	bool Active() { return S().active; }
	bool Finished() { return S().finished; }
	std::uint32_t Frames() { return S().frames; }
	std::uint64_t Bytes() { return S().bytes; }
	std::string Error() { return S().error; }

	void BeforeSelect(const P::Selector& a_selector, const P::Config& a_config, const double a_camera[3], const float a_viewProj[16], const float a_rect[4],
		std::uint32_t a_frame, P::FrameIn& io_in)
	{
		auto& s = S();
		if (!s.active)
			return;
		if (s.full) {
			End(&a_selector);  // the state after the last recorded Select, before this one
			return;
		}
		if (!s.startDone) {
			WriteBlob(kTagStart, a_selector);
			s.startDone = true;
			s.resetSerial = a_selector.ResetSerial();  // resets before the start are in the start blob
		} else
			WriteResets(a_selector);
		s.pending.clear();
		Buf b{ s.pending };
		b.Pod(a_frame);
		b.Raw(a_camera, sizeof(double) * 3);
		b.Raw(a_viewProj, sizeof(float) * 16);
		b.Raw(a_rect, sizeof(float) * 4);
		b.Pod(a_config);
		b.Pod<std::uint8_t>(a_config.forced ? 1 : 0);
		b.Pod<std::uint64_t>(a_config.forced ? a_config.forced->size() : 0);
		if (a_config.forced)
			for (const auto* l : *a_config.forced)
				b.Ptr(l);
		b.Pod<std::uint8_t>(a_config.owners ? 1 : 0);
		b.Pod<std::uint64_t>(a_config.owners ? a_config.owners->size() : 0);
		if (a_config.owners)
			for (const auto& [o, v] : *a_config.owners) {
				b.Ptr(o);
				b.Pod(v);
			}
		// (B8.B2) The reach point: its three doubles (the game's pointer is to its stack).
		const double noReach[3]{};
		b.Pod<std::uint8_t>(a_config.reachPoint ? 1 : 0);
		b.Raw(a_config.reachPoint ? a_config.reachPoint : noReach, sizeof(double) * 3);
		b.Pod<std::uint8_t>(io_in.sceneReady);
		b.Pod<std::uint8_t>(io_in.listOk);
		b.Pod<std::uint8_t>(io_in.keepSlotlessLit);
		b.Pod<std::uint8_t>(io_in.classify ? 1 : 0);
		b.Pod(io_in.classifyBudget);
		b.Ptr(io_in.player);
		b.Pod(io_in.msPerTick);
		b.Pod<std::uint64_t>(io_in.lights.size());
		for (const auto& l : io_in.lights)
			b.Pod(l);
		b.Pod<std::uint64_t>(io_in.roomBoxes.size());
		for (const auto& r : io_in.roomBoxes)
			b.Pod(r);
		s.lightsTotal += io_in.lights.size();
		s.oldClassifyFrames += io_in.classify ? 1 : 0;
		// Every QPC value Select reads goes into this frame's record (the replay serves them back).
		s.qpc.clear();
		s.qpcSource = io_in.qpc;
		io_in.qpc = &RecordingQpc;
		s.pendingOpen = true;
	}

	void PutOutputs(std::vector<std::uint8_t>& o_bytes, std::vector<std::pair<const char*, std::size_t>>& o_sections, const P::Selector& a_selector,
		std::uint32_t a_scan, const P::GpuSource* a_sources, const P::SelectorAsks& a_asks)
	{
		Buf b{ o_bytes };
		auto mark = [&](const char* a_name) { o_sections.emplace_back(a_name, o_bytes.size()); };
		mark("scan");
		b.Pod(a_scan);
		mark("sources");
		b.Raw(a_sources, sizeof(P::GpuSource) * P::kMaxSources);
		mark("tags");
		b.Pod<std::uint64_t>(a_selector.Tags().size());
		for (const auto& [l, t] : a_selector.Tags()) {
			b.Ptr(l);
			b.Pod(t);
		}
		mark("maskEntries");
		b.Pod<std::uint64_t>(a_selector.MaskEntries().size());
		for (const auto& m : a_selector.MaskEntries())
			b.Pod(m);
		mark("motion");
		b.Pod(a_selector.SlotMotion());
		mark("beams");
		for (const auto* l : a_selector.SlotBeams())
			b.Ptr(l);
		mark("fill");
		b.Pod(a_selector.FillEmitterBytes());
		mark("emitterSlots");
		b.Pod(a_selector.EmitterSlots());
		mark("decisions");
		b.Pod<std::uint64_t>(a_selector.Decisions().size());
		for (const auto& [l, d] : a_selector.Decisions()) {
			b.Ptr(l);
			b.Pod(d);
		}
		mark("stats");
		b.Pod(a_selector.GetStats());
		mark("reach");  // (B8.B2)
		b.Pod<std::uint64_t>(a_selector.Reaching().size());
		for (const auto& r : a_selector.Reaching())
			b.Pod(r);
		mark("asks.classify");
		b.Pod<std::uint64_t>(a_asks.classify.size());
		for (const auto& c : a_asks.classify) {
			b.Ptr(c.light);
			b.Pod(c.radius);
		}
	}

	void AfterSelect(const P::Selector& a_selector, std::uint32_t a_scan, const P::GpuSource* a_sources, const P::SelectorAsks& a_asks)
	{
		auto& s = S();
		if (!s.active || !s.pendingOpen)
			return;
		s.pendingOpen = false;
		Buf b{ s.pending };
		b.Pod<std::uint64_t>(s.qpc.size());
		for (const auto v : s.qpc)
			b.Pod(v);
		std::vector<std::uint8_t> outputs;
		std::vector<std::pair<const char*, std::size_t>> sections;
		PutOutputs(outputs, sections, a_selector, a_scan, a_sources, a_asks);
		b.Pod<std::uint64_t>(outputs.size());
		b.Raw(outputs.data(), outputs.size());
		WriteRecord(kTagFrame, s.pending);
		++s.frames;
		if (s.maxFrames > 0 && s.frames >= s.maxFrames)
			s.full = true;  // closes at the next End or Select
	}

	bool Read(const std::filesystem::path& a_folder, Recording& o_recording, std::string& o_error)
	{
		o_recording = Recording{};
		std::ifstream in(a_folder / "lightrec" / "frames.bin", std::ios::binary);
		if (!in.is_open()) {
			o_error = "no lightrec\\frames.bin (a capture from before S3.1b has no light-input recording)";
			return false;
		}
		std::vector<std::uint8_t> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		Cur c{ file.data(), file.data() + file.size() };
		std::vector<std::uint8_t> pendingResets;
		bool header = false;
		while (c.ok && c.p != c.end) {
			char tag[8];
			c.Raw(tag, 8);
			const auto size = c.Count(1);
			if (!c.ok)
				break;
			const std::uint8_t* payloadEnd = c.p + size;
			Cur r{ c.p, payloadEnd };
			const auto is = [&](const char(&a_tag)[8]) { return std::memcmp(tag, a_tag, 8) == 0; };
			const bool oldFormat = o_recording.version < 4;  // (after the header)
			if (!header) {
				// (B8.SF3) The header comes first: format version and struct sizes must match this build.
				if (!is(kTagHeader)) {
					o_error = "lightrec: no header record (a format 1 recording, from before s31b-definitions amendment 2)";
					return false;
				}
				header = true;
				o_recording.version = r.Get<std::uint32_t>();
				if (o_recording.version < kFormatVersionOldest || o_recording.version > kFormatVersion) {
					o_error = std::format("lightrec: format version {} (this screplay reads {} to {})", o_recording.version, kFormatVersionOldest, kFormatVersion);
					return false;
				}
				const auto n = r.Get<std::uint32_t>();
				if (n != std::size(kSizes)) {
					o_error = std::format("lightrec: {} struct sizes recorded, this screplay knows {}: read it with the screplay archived for this capture", n, std::size(kSizes));
					return false;
				}
				for (const auto& e : kSizes) {
					const auto recorded = r.Get<std::uint32_t>();
					if (recorded != e.size) {
						o_error = std::format("lightrec: written with sizeof({}) = {}, this screplay has {}: read it with the screplay archived for this capture (refout\\s31b\\d1-screplay)",
							e.name, recorded, e.size);
						return false;
					}
				}
				o_recording.build.resize(r.Get<std::uint32_t>());
				r.Raw(o_recording.build.data(), o_recording.build.size());
				if (!r.ok || r.p != r.end) {
					o_error = "lightrec: header malformed";
					return false;
				}
			} else if (is(kTagStart) || is(kTagEnd)) {
				if (is(kTagEnd))
					o_recording.resetsBeforeEnd = std::exchange(pendingResets, {});
				(is(kTagStart) ? o_recording.start : o_recording.end).assign(c.p, payloadEnd);
			} else if (is(kTagReset)) {
				const auto n = r.Get<std::uint32_t>();
				for (std::uint32_t i = 0; r.ok && i < n; ++i)
					pendingResets.push_back(r.Get<std::uint8_t>());
				if (!r.ok || r.p != r.end) {
					o_error = "lightrec: reset record malformed";
					return false;
				}
			} else if (oldFormat && is(kTagMirror)) {
				// Formats 2 and 3: the record of the check that ran beside the selection. Not read.
			} else if (is(kTagFrame)) {
				Frame& fr = o_recording.frames.emplace_back();
				fr.resetsBefore = std::exchange(pendingResets, {});
				r.Pod(fr.frame);
				r.Pod(fr.camera);
				r.Pod(fr.viewProj);
				r.Pod(fr.rect);
				fr.config.resize(sizeof(P::Config));
				r.Raw(fr.config.data(), fr.config.size());
				fr.hasForced = r.Get<std::uint8_t>() != 0;
				fr.forced.resize(static_cast<std::size_t>(r.Count(8)));
				for (auto& l : fr.forced)
					r.Ptr(l);
				fr.hasOwners = r.Get<std::uint8_t>() != 0;
				fr.owners.resize(static_cast<std::size_t>(r.Count(12)));
				for (auto& [o, v] : fr.owners) {
					r.Ptr(o);
					r.Pod(v);
				}
				fr.hasReach = r.Get<std::uint8_t>() != 0;
				r.Pod(fr.reach);
				fr.in.sceneReady = r.Get<std::uint8_t>() != 0;
				fr.in.listOk = r.Get<std::uint8_t>() != 0;
				fr.in.keepSlotlessLit = r.Get<std::uint8_t>() != 0;
				if (oldFormat)
					r.Get<std::uint8_t>();  // the mirror byte
				fr.oldClassify = r.Get<std::uint8_t>() != 0;
				r.Pod(fr.in.classifyBudget);
				r.Ptr(fr.in.player);
				r.Pod(fr.in.msPerTick);
				fr.in.lights.resize(static_cast<std::size_t>(r.Count(sizeof(P::LightIn))));
				for (auto& l : fr.in.lights) {
					r.Pod(l);
					if (o_recording.version < 3)
						l.read.hidden = false;  // (54k) padding in format 2
				}
				fr.in.roomBoxes.resize(static_cast<std::size_t>(r.Count(sizeof(P::RoomBox))));
				for (auto& b : fr.in.roomBoxes)
					r.Pod(b);
				fr.qpc.resize(static_cast<std::size_t>(r.Count(8)));
				for (auto& v : fr.qpc)
					r.Pod(v);
				fr.outputs.resize(static_cast<std::size_t>(r.Count(1)));
				r.Raw(fr.outputs.data(), fr.outputs.size());
				if (!r.ok || r.p != r.end) {
					o_error = std::format("lightrec: frame record {} malformed", o_recording.frames.size() - 1);
					return false;
				}
				if (oldFormat) {
					const std::size_t kept = OutputsWithoutOldAsks(fr.outputs);
					if (kept == 0) {
						o_error = std::format("lightrec: frame record {}: its outputs' sections do not add up", o_recording.frames.size() - 1);
						return false;
					}
					fr.outputs.resize(kept);
				}
			} else {
				o_error = std::format("lightrec: unknown record tag at byte {}", c.p - file.data() - 16);
				return false;
			}
			c.p = payloadEnd;
		}
		if (!c.ok) {
			o_error = "lightrec\\frames.bin truncated";
			return false;
		}
		if (!header) {
			o_error = "lightrec: empty recording (no header)";
			return false;
		}
		if (o_recording.start.empty()) {
			o_error = "lightrec: no start record (no Select ran while it recorded)";
			return false;
		}
		if (!pendingResets.empty())
			o_recording.resetsBeforeEnd = std::move(pendingResets);  // a failed capture's trailing resets (no end blob)
		return true;
	}
}
