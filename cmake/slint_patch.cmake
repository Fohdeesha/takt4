# Slint 1.18.1, patched at configure time: three things a show cannot do without.
#
# **The keyboard always has somewhere to go** (internal/core/window.rs). Slint drops the focus from
# an item that has been scrolled out of sight, hidden or destroyed, and a key pressed with nothing
# focused goes to nobody. takt4's Escape is PANIC, and it went dead after three notches of the wheel
# in the rule editor, or a click on a channel's × in the patch editor, until something else was
# clicked. The first item a window focuses — its `forward-focus`, the resting place each window
# has — is remembered, and takes the focus back when a key comes and nothing holds it. Not while a
# popup is open: a key then is the popup's.
#
# **A frame the display driver refuses is not the end of the program** (internal/renderers/skia/lib.rs,
# internal/backends/winit/event_loop.rs). A driver reset, a driver update or a remote desktop taking
# the screen fails one `SwapBuffers`; the error went up through the event loop, which stopped, and
# `slint_run_event_loop` unwraps what it is handed — a Rust panic, a fast fail, no report, and the
# outputs gone with it. The surface is made again instead and the frame drawn again: the same kind
# once, then on the processor, then once a second for as long as it takes.
# TAKT4_TEST_REFUSED_FRAMES=n refuses the first n frames after a window's first, which is how this is
# proved with the real window.
#
# **A window Windows will not give a name to still opens** (internal/backends/winit/accesskit.rs).
# What screen readers read a window through hangs a named property on it, and the names of a session
# are one table of 16,384 that every program shares: on a PC that has been up for weeks it can have
# next to none left. The refusal was unwrapped — a Rust panic, a second after takt4 was started, one
# time in four on the PC it was met on. The name is asked for first, until a slot comes free, and
# kept for the session; without one the window opens unseen by screen readers.
# TAKT4_TEST_NO_WINDOW_NAMES=1 has it refused, which is how this is proved.
#
# In place, because cargo builds from the checkout: each file is taken from the commit
# cmake/deps.cmake checks, patched, and written only when that is not what is there already, so an
# unchanged patch rebuilds nothing. Every edit is an exact-text replacement that stops the configure
# if Slint's text has changed, so a patch cannot silently stop applying. A change to this file is a
# cold Slint build on CI: its name is in the cache key in .github/workflows/full.yml.

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_FILE}")

function(takt4_patch_slint what anchor replacement)
  string(FIND "${slint_patched}" "${anchor}" first)
  string(FIND "${slint_patched}" "${anchor}" last REVERSE)
  if(first EQUAL -1 OR NOT first EQUAL last)
    message(FATAL_ERROR
      "cmake/slint_patch.cmake: the text for \"${what}\" is not in Slint's ${slint_file} exactly "
      "once. Slint has changed; re-check the patch against it before building.")
  endif()
  string(REPLACE "${anchor}" "${replacement}" patched "${slint_patched}")
  set(slint_patched "${patched}" PARENT_SCOPE)
endfunction()

# The file as the pinned commit has it, into slint_patched.
macro(takt4_open_slint file)
  set(slint_file "${file}")
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" -C "${takt4_slint_source}" show "HEAD:${slint_file}"
    OUTPUT_VARIABLE slint_patched
    RESULT_VARIABLE slint_read)
  if(NOT slint_read EQUAL 0)
    message(FATAL_ERROR "cmake/slint_patch.cmake: Slint has no ${slint_file}")
  endif()
  string(REPLACE "\r\n" "\n" slint_patched "${slint_patched}")
endmacro()

macro(takt4_write_slint)
  file(READ "${takt4_slint_source}/${slint_file}" slint_there)
  string(REPLACE "\r\n" "\n" slint_there "${slint_there}")
  if(NOT slint_there STREQUAL slint_patched)
    file(WRITE "${takt4_slint_source}/${slint_file}" "${slint_patched}")
    message(STATUS "takt4: patched Slint's ${slint_file}")
  endif()
endmacro()

# ---------------------------------------------------------------------------------------
takt4_open_slint("internal/core/window.rs")

takt4_patch_slint("the resting item" [==[
    pub focus_item: RefCell<crate::item_tree::ItemWeak>,
    focus_item_visibility_tracker: ChangeTracker,]==] [==[
    pub focus_item: RefCell<crate::item_tree::ItemWeak>,
    /// takt4 (cmake/slint_patch.cmake): the first item the window focused, its `forward-focus`,
    /// which takes the focus back when a key comes and nothing visible holds it.
    resting_focus_item: RefCell<crate::item_tree::ItemWeak>,
    focus_item_visibility_tracker: ChangeTracker,]==])

takt4_patch_slint("the resting item, made" [==[
            focus_item: Default::default(),
            focus_item_visibility_tracker: Default::default(),]==] [==[
            focus_item: Default::default(),
            resting_focus_item: Default::default(),
            focus_item_visibility_tracker: Default::default(),]==])

takt4_patch_slint("the resting item, forgotten with its component" [==[
        self.focus_item.replace(Default::default());
        self.mouse_input_state.replace(Default::default());]==] [==[
        self.focus_item.replace(Default::default());
        self.resting_focus_item.replace(Default::default());
        self.mouse_input_state.replace(Default::default());]==])

takt4_patch_slint("the resting item, remembered" [==[
        let current_focus_item = self.focus_item.borrow().clone();
        if let Some(current_focus_item_rc) = current_focus_item.upgrade() {
            if set_focus {]==] [==[
        // takt4 (cmake/slint_patch.cmake)
        if set_focus
            && reason == FocusReason::Programmatic
            && self.active_popups.borrow().is_empty()
            && self.resting_focus_item.borrow().upgrade().is_none()
        {
            *self.resting_focus_item.borrow_mut() = new_focus_item.downgrade();
        }

        let current_focus_item = self.focus_item.borrow().clone();
        if let Some(current_focus_item_rc) = current_focus_item.upgrade() {
            if set_focus {]==])

takt4_patch_slint("a key with nothing focused" [==[
            // Reset the focus... not great, but better than keeping it.
            self.take_focus_item(&FocusEvent::FocusOut(FocusReason::TabNavigation));
            item = None;
        }
]==] [==[
            // Reset the focus... not great, but better than keeping it.
            self.take_focus_item(&FocusEvent::FocusOut(FocusReason::TabNavigation));
            item = None;
        }

        // takt4 (cmake/slint_patch.cmake): back to the window's resting place, so that a key it
        // listens for is still heard after what held the focus was scrolled away or destroyed.
        // Not with a popup open, tooltips apart: a key then is the popup's.
        if item.is_none()
            && self
                .active_popups
                .borrow()
                .iter()
                .all(|popup| matches!(popup.window_kind, WindowKind::ToolTip))
        {
            let resting = self.resting_focus_item.borrow().upgrade().filter(|i| i.is_visible());
            if let Some(resting) = resting {
                self.set_focus_item(&resting, true, FocusReason::Programmatic);
                item = self.focus_item.borrow().upgrade();
            }
        }
]==])

takt4_write_slint()

# ---------------------------------------------------------------------------------------
takt4_open_slint("internal/renderers/skia/lib.rs")

takt4_patch_slint("what a surface is made from" [==[
    dirty_region_history: RefCell<[DirtyRegion; 3]>,
    shared_context: SkiaSharedContext,
}
]==] [==[
    dirty_region_history: RefCell<[DirtyRegion; 3]>,
    shared_context: SkiaSharedContext,
    /// takt4 (cmake/slint_patch.cmake): what the surface was made from, to make it again when the
    /// display refuses a frame. None for a surface Slint did not make itself.
    surface_source: RefCell<Option<SurfaceSource>>,
    /// Frames refused in a row, a resize that failed counted as one.
    refused_frames: Cell<u32>,
    /// Frames still to be refused on purpose, once the window has drawn one:
    /// TAKT4_TEST_REFUSED_FRAMES.
    refuse_on_purpose: Cell<u32>,
    drawn_once: Cell<bool>,
}

/// takt4 (cmake/slint_patch.cmake): see `SkiaRenderer::surface_source`.
#[derive(Clone)]
struct SurfaceSource {
    window_handle: Arc<dyn raw_window_handle::HasWindowHandle + Send + Sync>,
    display_handle: Arc<dyn raw_window_handle::HasDisplayHandle + Send + Sync>,
    requested_graphics_api: Option<RequestedGraphicsAPI>,
    transparent: bool,
}
]==])

takt4_patch_slint("those fields, made" [==[
            shared_context: context.clone(),
        }
    }

    #[cfg(skia_windowed)]
    pub fn default(]==] [==[
            shared_context: context.clone(),
            surface_source: Default::default(),
            refused_frames: Default::default(),
            refuse_on_purpose: Default::default(),
            drawn_once: Default::default(),
        }
    }

    #[cfg(skia_windowed)]
    pub fn default(]==])

takt4_patch_slint("a suspended window's handles let go of" [==[
        // trying to create a second synchronization object and that's not allowed.
        self.clear_surface();
        Ok(())
    }]==] [==[
        // trying to create a second synchronization object and that's not allowed.
        self.clear_surface();
        self.surface_source.replace(None); // takt4: it holds the window
        self.refused_frames.set(0);
        Ok(())
    }]==])

takt4_patch_slint("a window's handles kept" [==[
        self.suspend()?;
        let surface = (self.surface_factory)(
            &self.shared_context,
            window_handle,
            display_handle,
            size,
            requested_graphics_api,
        )?;
        surface.set_transparent(transparent)?;
        self.set_surface(surface);
        Ok(())
    }]==] [==[
        self.suspend()?;
        // takt4 (cmake/slint_patch.cmake)
        let source = SurfaceSource {
            window_handle: window_handle.clone(),
            display_handle: display_handle.clone(),
            requested_graphics_api: requested_graphics_api.clone(),
            transparent,
        };
        let surface = (self.surface_factory)(
            &self.shared_context,
            window_handle,
            display_handle,
            size,
            requested_graphics_api,
        )?;
        surface.set_transparent(transparent)?;
        self.set_surface(surface);
        self.surface_source.replace(Some(source));
        self.refuse_on_purpose.set(
            std::env::var("TAKT4_TEST_REFUSED_FRAMES")
                .ok()
                .and_then(|n| n.parse().ok())
                .unwrap_or_default(),
        );
        Ok(())
    }

    /// takt4 (cmake/slint_patch.cmake): the display refused a frame. A new surface, and the frame
    /// asked for again: the same kind the first time, the processor's own after that, and once a
    /// second while neither can be had. Never an error, which would end the event loop and the
    /// program with it.
    fn replace_surface(&self, window_adapter: &Rc<dyn WindowAdapter>, size: PhysicalWindowSize) {
        let Some(source) = self.surface_source.borrow().clone() else { return };
        let refused = self.refused_frames.get().saturating_add(1);
        self.refused_frames.set(refused);
        self.clear_surface();
        #[cfg(skia_backend_software)]
        let factory: SurfaceFactoryFn = if refused > 1 {
            surface_factory::<software_surface::SoftwareSurface>
        } else {
            self.surface_factory
        };
        #[cfg(not(skia_backend_software))]
        let factory = self.surface_factory;
        let made = factory(
            &self.shared_context,
            source.window_handle,
            source.display_handle,
            size,
            source.requested_graphics_api,
        )
        .and_then(|surface| {
            surface.set_transparent(source.transparent)?;
            Ok(surface)
        });
        match made {
            Ok(surface) => {
                i_slint_core::debug_log!(
                    "takt4: drawing again, on a new {} surface",
                    surface.name()
                );
                self.set_surface(surface);
            }
            Err(error) => {
                if refused < 4 {
                    i_slint_core::debug_log!("takt4: no new surface to draw on: {error}");
                }
            }
        }
        let wait = if refused <= 2 { 16 } else { 1000 };
        let window = Rc::downgrade(window_adapter);
        i_slint_core::timers::Timer::single_shot(
            core::time::Duration::from_millis(wait),
            move || {
                if let Some(window) = window.upgrade() {
                    window.request_redraw();
                }
            },
        );
    }]==])

takt4_patch_slint("a refused frame" [==[
        let window_adapter = self.window_adapter()?;
        let size = window_adapter.window().size();
        self.internal_render_with_post_callback(0., (0., 0.), size, None)
    }]==] [==[
        let window_adapter = self.window_adapter()?;
        let size = window_adapter.window().size();
        // takt4 (cmake/slint_patch.cmake)
        if self.surface_source.borrow().is_none() {
            return self.internal_render_with_post_callback(0., (0., 0.), size, None);
        }
        let drawn = if self.surface.borrow().is_none() {
            Err("there is no surface to draw on".to_string().into())
        } else if self.refuse_on_purpose.get() > 0 && self.drawn_once.get() {
            self.refuse_on_purpose.set(self.refuse_on_purpose.get() - 1);
            Err("refused on purpose (TAKT4_TEST_REFUSED_FRAMES)".to_string().into())
        } else {
            self.internal_render_with_post_callback(0., (0., 0.), size, None)
        };
        match drawn {
            Ok(outcome) => {
                self.refused_frames.set(0);
                self.drawn_once.set(true);
                Ok(outcome)
            }
            Err(error) => {
                let error: PlatformError = error;
                if self.refused_frames.get() < 3 {
                    i_slint_core::debug_log!("takt4: the display refused a frame: {error}");
                }
                self.replace_surface(&window_adapter, size);
                Ok(DrawOutcome::Success) // the next one is already asked for
            }
        }
    }]==])

takt4_patch_slint("a refused resize" [==[
        if let Some(surface) = self.surface.borrow().as_ref() {
            surface.resize_event(size)
        } else {
            Ok(())
        }
    }]==] [==[
        let resized = match self.surface.borrow().as_ref() {
            Some(surface) => surface.resize_event(size),
            None => Ok(()),
        };
        // takt4 (cmake/slint_patch.cmake): as a refused frame is.
        match resized {
            Err(error) if self.surface_source.borrow().is_some() => {
                i_slint_core::debug_log!("takt4: the display refused a resize: {error}");
                self.replace_surface(&self.window_adapter()?, size);
                Ok(())
            }
            resized => resized,
        }
    }]==])

takt4_write_slint()

# ---------------------------------------------------------------------------------------
takt4_open_slint("internal/backends/winit/accesskit.rs")

takt4_patch_slint("the adapter, or none" [==[
pub struct AccessKitAdapter {
    inner: accesskit_winit::Adapter,]==] [==[
pub struct AccessKitAdapter {
    inner: AdapterOrNone,]==])

takt4_patch_slint("the adapter, made if it can be" [==[
            inner: accesskit_winit::Adapter::with_event_loop_proxy(
                active_event_loop,
                winit_window,
                proxy,
            ),]==] [==[
            inner: AdapterOrNone(window_can_be_named().then(|| {
                accesskit_winit::Adapter::with_event_loop_proxy(
                    active_event_loop,
                    winit_window,
                    proxy,
                )
            })),]==])

takt4_patch_slint("what stands in for the adapter" [==[
const NODE_ID_INDEX_BITS: u32 = 16;
]==] [==[
/// takt4 (cmake/slint_patch.cmake): the adapter, or nothing for a window that could not be named.
struct AdapterOrNone(Option<accesskit_winit::Adapter>);

impl AdapterOrNone {
    fn update_if_active(&mut self, updater: impl FnOnce() -> TreeUpdate) {
        if let Some(adapter) = self.0.as_mut() {
            adapter.update_if_active(updater);
        }
    }

    fn process_event(
        &mut self,
        window: &winit::window::Window,
        event: &winit::event::WindowEvent,
    ) {
        if let Some(adapter) = self.0.as_mut() {
            adapter.process_event(window, event);
        }
    }
}

/// takt4 (cmake/slint_patch.cmake): whether AccessKit's window property has a name to be kept
/// under. Asked once, and what is got is never given back: a name already in the table is never
/// refused, to this window or the next.
#[cfg(windows)]
fn window_can_be_named() -> bool {
    #[link(name = "kernel32")]
    unsafe extern "system" {
        fn GlobalAddAtomW(name: *const u16) -> u16;
    }
    static NAMED: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *NAMED.get_or_init(|| {
        let name: Vec<u16> = "AccessKitAdapter\0".encode_utf16().collect();
        // A quarter of a second of asking, at five microseconds a time: the longest run of
        // refusals measured, on a table with some twenty slots left, was 1,774.
        let named = std::env::var_os("TAKT4_TEST_NO_WINDOW_NAMES").is_none()
            && (0..50_000).any(|_| unsafe { GlobalAddAtomW(name.as_ptr()) } != 0);
        if !named {
            i_slint_core::debug_log!(
                "takt4: Windows has no room left for the names of windows, so screen readers \
                 cannot see takt4's; restarting the PC makes room"
            );
        }
        named
    })
}

#[cfg(not(windows))]
fn window_can_be_named() -> bool {
    true
}

const NODE_ID_INDEX_BITS: u32 = 16;
]==])

takt4_write_slint()

# ---------------------------------------------------------------------------------------
takt4_open_slint("internal/backends/winit/event_loop.rs")

takt4_patch_slint("an error from one window's event" [==[
        if let Err(err) = result {
            self.loop_error = Some(err);
            event_loop.exit();
        }
    }

    fn user_event(]==] [==[
        // takt4 (cmake/slint_patch.cmake): said, and gone on from. Ending the loop here ended the
        // program: whoever called it unwraps the error.
        if let Err(err) = result {
            i_slint_core::debug_log!("takt4: a window event failed: {err}");
        }
    }

    fn user_event(]==])

takt4_write_slint()
