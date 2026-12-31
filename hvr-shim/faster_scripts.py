"""Makes playback cheaper in Thru3D's own scripts:  py faster_scripts.py <Thru3D scripts dir> <output dir>
Writes changed copies of the scripts below; the originals are only read. A text to replace that is not found exactly
once stops the build. The picture is not touched: only work that shows nothing runs less often."""
import os, sys

CHANGES = {
'main.gd': [
# A film alone: no menu, pointer, button or room in use, for half a second.
('func _process_main(delta: float) -> void:\n', '''## A film on its own: no menu, pointer, button or room is in use, and has not been for half a second. What only
## follows a pointer then runs on every second frame, one half on even and one half on odd frames.
var _quiet := false
var _quiet_since := 0
var _hover_delta := 0.0
var _feedback_delta := 0.0
func _find_quiet() -> bool:
	var film: bool = video != null and not photo_active and video.media.state == "playing" and _input_focused() \\
		and _grab.is_empty() and interface_move.capture.is_empty() and _ray_reveal.is_empty() and screen_edit_lock.capture.is_empty() \\
		and _scene_pinch.hand.is_empty() and controller_bindings.down.values().all(func(keys): return keys.is_empty()) \\
		and hand_pointers.values().all(func(pointer): return not pointer.down) \\
		and not mouse_pointer.owning and not speed_hold.active() and not reverse_hold.active() and not video.pip.active() \\
		and not (wrist_watch and wrist_watch.visible) and not (scene_import and scene_import.movable()) \\
		and not (book and book.active) and not (model_viewer and model_viewer.active) \\
		and not _concert_active() and not _cinema_scene_active() and not _input_feedback_visible()
	if not film: _quiet_since = Time.get_ticks_msec()
	return film and Time.get_ticks_msec() - _quiet_since > 500

var _comic_shown := false

func _process_main(delta: float) -> void:
	_quiet = false
	_hover_delta += delta
	_feedback_delta += delta
	var turn := Engine.get_process_frames() % 4
'''),
('	if is_instance_valid(airplay_session): airplay_session.tick()\n',
 '''	# Waiting for a sender: asking on every fourth frame is enough.
	if is_instance_valid(airplay_session) and (turn == 0 or airplay_session.epoch > 0 or airplay_session.player_mode \\
			or airplay_session.ending or airplay_session._display_stopping or not airplay_session.retained.is_empty()): airplay_session.tick()
'''),
('		video.captures.tick()\n		if capture_overlay:\n', '''		_quiet = _find_quiet()
		var capturing: bool = turn == 2 or not _quiet or not video.captures.recording.is_empty() or not video.captures.jobs.is_empty()
		if capturing: video.captures.tick()
		if capture_overlay and (capturing or capture_overlay.visible):
'''),
('	_update_wrist_watch(delta)\n	_update_hand_input(delta)\n	_disc_menu_hover()\n', '''	var hover_turn: bool = not _quiet or turn % 2 == 0
	if hover_turn:
		_update_wrist_watch(_hover_delta)
		_hover_delta = 0.0
	_update_hand_input(delta)
	_disc_menu_hover()
'''),
('	screen_edit_lock.update()\n	_update_screen_rotation_control()\n	_update_interface_move()\n	_sync_login_window()\n	_update_eye_move_handle()\n',
 '''	if hover_turn:
		screen_edit_lock.update()
		_update_screen_rotation_control()
	_update_interface_move()
	_sync_login_window()
	if hover_turn: _update_eye_move_handle()
'''),
('	if photo and video:\n		var comic_voice', '''	# One more pass after the pictures close stops the reader; then only its background work is left.
	if photo and video and (photo_active or _comic_shown or turn == 3):
		_comic_shown = photo_active
		var comic_voice'''),
('	_update_corner_hover()\n	_update_flat_grab_stick(', '	if hover_turn: _update_corner_hover()\n	_update_flat_grab_stick('),
('	_process_sticks(left, right, delta)\n	FrameTimer', '''	if not _quiet or not hover_turn or left.length() > 0.05 or right.length() > 0.05:
		_process_sticks(left, right, _feedback_delta if _quiet and not hover_turn else delta)
	FrameTimer'''),
('	_ft = FrameTimer.start()\n	_update_controller_feedback(delta)\n', '''	_ft = FrameTimer.start()
	if not _quiet or not hover_turn:
		_update_controller_feedback(_feedback_delta)
		_feedback_delta = 0.0
'''),
('func _sync_display_policy() -> void:\n', '''func _sync_display_policy() -> void:
	if _quiet and Engine.get_process_frames() % 2 == 1:
		# The frame counters need every frame, the choices below do not.
		var rate_now := _display_refresh()
		display.note_frame(Time.get_ticks_usec(), rate_now, display.session_state == "session_focussed" and not (shader_warmup and shader_warmup.busy()))
		var slow_window: Dictionary = frame_budget.tick(get_viewport(), rate_now,
			{"playing": true, "passthrough": display.applied_passthrough, "menu_layers": display.menu_layers})
		if not slow_window.is_empty():
			slow_window.merge(_picture_copy_diagnostics())
			Log.record("frame_budget", slow_window)
		return
'''),
],
'mpv_video_display.gd': [
# Every film frame laid the whole screen out again and reported a change, which made the app redo its background.
('func _present_pending() -> void:\n', '''## What the layout of the picture and the rest of the app depend on. While it stays the same in steady playback, a
## further film frame needs no new layout and no report; both still come four times a second.
var _pair_state := []
var _pair_state_ms := 0
func _same_as_last_pair() -> bool:
	var state := [local_uri, media.session_id, media.logical_session_id, media.generation, media.format_revision, media.effect_revision,
		media.format, media.error, picker_error, geometry, stereo_sbs, top_bottom, swap_eyes, viewing_eye, layer_rotation, _rvm_alpha, depth_enabled,
		depth_requested, alpha_requested, _binding.warped, _binding.layer, material.shader, screen_curve, screen_scale, screen_distance,
		screen_rotation, screen_preset, _trim, cinema.enabled]
	var now := Time.get_ticks_msec()
	if state == _pair_state and now - _pair_state_ms < 250: return true
	_pair_state = state; _pair_state_ms = now
	return false

func _present_pending() -> void:
'''),
('	var previous_portrait_distance := portrait.distance\n	_apply_geometry()\n', '''	var previous_portrait_distance := portrait.distance
	var steady: bool = not _waiting_first and control.in_flight == 0 and media.state == "playing" and media.frame_counter > 1 \\
		and _pending_revision.is_empty() and not mode_transition.active() and _same_as_last_pair()
	if steady and geometry == Geometry.Geometry.FLAT and not depth_requested and not alpha_requested and not packed_file \\
			and not chroma.wanted() and not black_bars.automatic and not black_bars.editing:
		material.set_shader_parameter("stereo_sbs", stereo_sbs or _binding.warped) # the bind above set the file's own value
	else: _apply_geometry()
'''),
('		_debug_pairs.append(claimed.duplicate(true))\n		_write_debug_report()\n	changed.emit()\n',
 '		_debug_pairs.append(claimed.duplicate(true))\n		_write_debug_report()\n	if not steady: changed.emit()\n'),
],
'photo_display.gd': [
('func _process(delta: float) -> void:\n	animation.tick()\n', '''var _closed_delta := 0.0
func _process(delta: float) -> void:
	# No picture open: only leftovers of background work.
	_closed_delta += delta
	if local_uri.is_empty() and index < 0 and pending_index < 0 and not loading and not panel.visible \\
			and not _thread and not _depth_thread and not _portrait_thread and Engine.get_process_frames() % 4 != 1: return
	delta = _closed_delta; _closed_delta = 0.0
	animation.tick()
'''),
],
'modern_ui/library.gd': [
('func _process(delta: float) -> void:\n	super(delta)\n', '''var _hidden_delta := 0.0
func _process(delta: float) -> void:
	# Hidden behind a film: its downloads and lists are looked after on every fourth frame.
	_hidden_delta += delta
	if not is_visible_in_tree() and not web_browser.active() and web_browser.windows.is_empty() and Engine.get_process_frames() % 4 != 3: return
	delta = _hidden_delta; _hidden_delta = 0.0
	super(delta)
'''),
],
'frame_diagnostics.gd': [
# Timing the drawing costs time on this GPU. The log keeps the frame rate and loses render_cpu_ms and render_gpu_ms.
('		if not _timed:\n			_timed = true\n			RenderingServer.viewport_set_measure_render_time(rid, true)\n', ''),
],
'scene_import/scene_import_controller.gd': [
('func _process(delta: float) -> void:\n', '''func _process(delta: float) -> void:
	if not _shown and not _light_thread and Engine.get_process_frames() % 4 != 2: return
'''),
],
'atmosphere/atmosphere_controller.gd': [
('func _process(delta: float) -> void:\n	if app == null: return\n', '''var _idle_delta := 0.0
func _process(delta: float) -> void:
	if app == null: return
	# No particles chosen: look for a choice on every fourth frame.
	_idle_delta += delta
	if str(last.get("theme", "")).is_empty() and field.theme.is_empty() and sound.level <= 0.0 and Engine.get_process_frames() % 4 != 0: return
	delta = _idle_delta; _idle_delta = 0.0
'''),
],
}

if __name__ == '__main__':
    source, out = sys.argv[1:]
    for name, changes in CHANGES.items():
        text = open(os.path.join(source, name), encoding='utf-8', newline='').read().replace('\r\n', '\n')
        for old, new in changes:
            assert text.count(old) == 1, (name, text.count(old), old)
            text = text.replace(old, new)
        path = os.path.join(out, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        open(path, 'w', encoding='utf-8', newline='\n').write(text)
