// (S3.1b C11, tools\screfrender\s31b-definitions.md B1 / B3) The light-input recording, Selector subset: writer and reader (LightRec.h).
#include "LightRec.h"

#include "PointLights.h"

#include <cstring>
#include <format>
#include <fstream>
#include <type_traits>

namespace RayTracingLightRec
{
	using json = nlohmann::json;

	static_assert(std::is_trivially_copyable_v<P::LightIn>, "LightIn is recorded as raw bytes");
	static_assert(std::is_trivially_copyable_v<P::RoomBox>, "RoomBox is recorded as raw bytes");
	static_assert(std::is_trivially_copyable_v<P::Config>, "Config is recorded as raw bytes (its two vector pointers patched on read)");
	static_assert(std::is_trivially_copyable_v<P::GpuSource>, "GpuSource is recorded as raw bytes");
	static_assert(std::is_trivially_copyable_v<P::MaskEntry>, "MaskEntry is recorded as raw bytes");
	static_assert(std::is_trivially_copyable_v<P::Stats>, "Stats is recorded as raw bytes");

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

		constexpr char kTagStart[8] = { 's', 't', 'a', 'r', 't', 0, 0, 0 };
		constexpr char kTagFrame[8] = { 'f', 'r', 'a', 'm', 'e', 0, 0, 0 };
		constexpr char kTagEnd[8] = { 'e', 'n', 'd', 0, 0, 0, 0, 0 };

		struct State
		{
			std::ofstream out;
			std::filesystem::path folder;
			bool active = false;
			bool finished = false;
			bool startDone = false;
			std::uint32_t maxFrames = 0;
			std::uint32_t frames = 0;
			std::uint64_t bytes = 0;
			std::uint64_t lightsTotal = 0;
			std::uint32_t oldClassifyFrames = 0;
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
			const json layout{ { "format", "cs-lightrec (S3.1b, tools\\screfrender\\s31b-definitions.md B1)" }, { "version", 1 },
				{ "records", "each: tag 8 bytes ('start', 'frame', 'end'), u64 payload bytes, payload; little-endian" },
				{ "start / end", "the Selector state blob v3 (Selector::StateBlob) before the first / after the last recorded Select" },
				{ "frame",
					"frame u32, camera 3xf64, viewProj 16xf32, rect 4xf32; Config raw (sizeof below), forced: u8 set + u64 n + n ptr, owners: u8 set + u64 n + n (ptr u64, "
					"u32); FrameIn: sceneReady, listOk, keepSlotlessLit, mirror, oldClassify u8 each, classifyBudget u32, player ptr, msPerTick f64, u64 n + n LightIn "
					"raw, u64 n + n RoomBox raw; u64 n + n QPC i64 (every value Select read, in order); u64 outputs bytes + PutOutputs (scan u32, GpuSource[64] raw, "
					"tags u64 n + (ptr, u32), mask entries u64 n + raw, motion 64 u8, beams 64 ptr, fill 64 u8, emitterSlots u64, decisions u64 n + (ptr, u16), Stats "
					"raw, asks: classify u64 n + (ptr, f32), history u64 n + (ptr, ptr, u32, ptr), presence u64 n + ptr)" },
				{ "sizeof", { { "Config", sizeof(P::Config) }, { "LightIn", sizeof(P::LightIn) }, { "RoomBox", sizeof(P::RoomBox) }, { "GpuSource", sizeof(P::GpuSource) },
								{ "MaskEntry", sizeof(P::MaskEntry) }, { "Stats", sizeof(P::Stats) } } },
				{ "frames", s.frames }, { "lights", s.lightsTotal }, { "oldClassifyFrames", s.oldClassifyFrames }, { "bytes", s.bytes },
				{ "error", s.error } };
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
		return true;
	}

	void End(const P::Selector* a_selector)
	{
		auto& s = S();
		if (!s.active)
			return;
		if (a_selector && s.startDone)
			WriteBlob(kTagEnd, *a_selector);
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
		if (!s.startDone) {
			WriteBlob(kTagStart, a_selector);
			s.startDone = true;
		}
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
		b.Pod<std::uint8_t>(io_in.sceneReady);
		b.Pod<std::uint8_t>(io_in.listOk);
		b.Pod<std::uint8_t>(io_in.keepSlotlessLit);
		b.Pod<std::uint8_t>(io_in.mirror);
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
		mark("asks.classify");
		b.Pod<std::uint64_t>(a_asks.classify.size());
		for (const auto& c : a_asks.classify) {
			b.Ptr(c.light);
			b.Pod(c.radius);
		}
		mark("asks.history");
		b.Pod<std::uint64_t>(a_asks.history.size());
		for (const auto& h : a_asks.history) {
			b.Ptr(h.light);
			b.Ptr(h.historyNiLight);
			b.Pod(h.historySerial);
			b.Ptr(h.niLight);
		}
		mark("asks.presence");
		b.Pod<std::uint64_t>(a_asks.presence.size());
		for (const auto* l : a_asks.presence)
			b.Ptr(l);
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
		if (s.maxFrames > 0 && s.frames >= s.maxFrames) {
			WriteBlob(kTagEnd, a_selector);
			Close();
		}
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
		while (c.ok && c.p != c.end) {
			char tag[8];
			c.Raw(tag, 8);
			const auto size = c.Count(1);
			if (!c.ok)
				break;
			const std::uint8_t* payloadEnd = c.p + size;
			if (std::memcmp(tag, kTagStart, 8) == 0 || std::memcmp(tag, kTagEnd, 8) == 0) {
				auto& blob = std::memcmp(tag, kTagStart, 8) == 0 ? o_recording.start : o_recording.end;
				blob.assign(c.p, payloadEnd);
				c.p = payloadEnd;
				continue;
			}
			if (std::memcmp(tag, kTagFrame, 8) != 0) {
				o_error = std::format("lightrec: unknown record tag at byte {}", c.p - file.data() - 16);
				return false;
			}
			Cur f{ c.p, payloadEnd };
			Frame& fr = o_recording.frames.emplace_back();
			f.Pod(fr.frame);
			f.Pod(fr.camera);
			f.Pod(fr.viewProj);
			f.Pod(fr.rect);
			fr.config.resize(sizeof(P::Config));
			f.Raw(fr.config.data(), fr.config.size());
			fr.hasForced = f.Get<std::uint8_t>() != 0;
			fr.forced.resize(static_cast<std::size_t>(f.Count(8)));
			for (auto& l : fr.forced)
				f.Ptr(l);
			fr.hasOwners = f.Get<std::uint8_t>() != 0;
			fr.owners.resize(static_cast<std::size_t>(f.Count(12)));
			for (auto& [o, v] : fr.owners) {
				f.Ptr(o);
				f.Pod(v);
			}
			fr.in.sceneReady = f.Get<std::uint8_t>() != 0;
			fr.in.listOk = f.Get<std::uint8_t>() != 0;
			fr.in.keepSlotlessLit = f.Get<std::uint8_t>() != 0;
			fr.in.mirror = f.Get<std::uint8_t>() != 0;
			fr.oldClassify = f.Get<std::uint8_t>() != 0;
			f.Pod(fr.in.classifyBudget);
			f.Ptr(fr.in.player);
			f.Pod(fr.in.msPerTick);
			fr.in.lights.resize(static_cast<std::size_t>(f.Count(sizeof(P::LightIn))));
			for (auto& l : fr.in.lights)
				f.Pod(l);
			fr.in.roomBoxes.resize(static_cast<std::size_t>(f.Count(sizeof(P::RoomBox))));
			for (auto& r : fr.in.roomBoxes)
				f.Pod(r);
			fr.qpc.resize(static_cast<std::size_t>(f.Count(8)));
			for (auto& v : fr.qpc)
				f.Pod(v);
			fr.outputs.resize(static_cast<std::size_t>(f.Count(1)));
			f.Raw(fr.outputs.data(), fr.outputs.size());
			if (!f.ok || f.p != f.end) {
				o_error = std::format("lightrec: frame record {} malformed", o_recording.frames.size() - 1);
				return false;
			}
			c.p = payloadEnd;
		}
		if (!c.ok) {
			o_error = "lightrec\\frames.bin truncated";
			return false;
		}
		if (o_recording.start.empty()) {
			o_error = "lightrec: no start record";
			return false;
		}
		return true;
	}
}
