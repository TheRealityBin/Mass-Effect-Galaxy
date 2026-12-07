// Internal interface between the Objective-C runtime core (hle_objc.cpp) and the host class library (hle_uikit.cpp).
#pragma once
#include "hle.h"
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace hle {
// A host-implemented object: a 16-byte guest block {isa, id} whose state lives here.
struct HostObj {
    std::string cls, str; int rc = 1;
    std::vector<uint32_t> items;       // NSArray / NSMutableArray elements, CALayer sublayers
    std::vector<uint8_t> bytes;        // UIImage / CGImage RGBA8 pixels
    int w = 0, h = 0;
};
uint32_t new_obj(const std::string& cls, const std::string& str = "");
HostObj* obj_of(uint32_t guestPtr);                 // nullptr if not a host object
void free_host_obj(uint32_t addr);                   // free a host object the runner holds the last reference to
uint32_t class_addr(const std::string& cls);        // guest address of a host class object
std::string str_of(uint32_t p);                     // NSString / CFString / constant string -> std::string
std::string objc_description(uint32_t obj);         // for %@ in format strings

using Method = std::function<void(Cpu*)>;
void cls_method(const char* cls, const char* sel, Method f);     // +[Class sel]
void inst_method(const char* cls, const char* sel, Method f);    // -[Class sel]
void add_super(const std::string& cls, const std::string& super);
uint32_t send(Cpu* c, uint32_t recv, const char* sel, uint32_t a2 = 0, uint32_t a3 = 0);
bool responds(uint32_t self, const std::string& sel);
uint32_t sendv(Cpu* c, uint32_t recv, const char* sel, const std::vector<uint32_t>& args);   // any number of argument words
uint32_t game_class_named(const std::string& name);
std::string host_class_of(uint32_t obj);                               // host class an object behaves as (game subclasses -> their host superclass)
std::string host_superclass(const std::string& cls);
uint32_t sel_addr(const std::string& s);                               // the guest SEL for a selector name (interned)                    // a game-defined class object, or 0
void set_outlet(Cpu* c, uint32_t obj, const std::string& name, uint32_t value);              // KVC: setter if any, else the ivar
uint32_t send3(Cpu* c, uint32_t recv, const char* sel, uint32_t a2, uint32_t a3, uint32_t a4);   // adds one stack argument
const std::string& sel_name(uint32_t selPtr);

// Property bag: UIKit/CoreAnimation objects keep unmodelled setter values here, keyed by object address
// (so it works for host objects and for guest-allocated instances of game subclasses).
using Props = std::map<std::string, std::vector<uint32_t>>;
Props& props(uint32_t obj);
bool is_uikit_class(const std::string& cls);

// Format a printf-style string whose arguments start at register/stack slot `firstArg`; %@ prints objc_description.
std::string format_args(Cpu* c, int firstArg, const std::string& fmt);

// Deliver queued events (notifications today; timers and frames later). Stand-in for the main run loop.
void run_loop_pending(Cpu* c);
// Fire NSTimers in due order on a virtual clock (fast-forwards; no sleeping), draining the event queue between firings.
void run_timers(Cpu* c, int maxFirings);

std::vector<uint32_t> ui_view_roots();              // objects with subviews that are nobody's subview (contains the UIWindow)
extern int g_uiRevealFrame;                        // runner --ui-reveal F (debug)
extern bool g_dumpLayers;                          // runner --dump-layers: print the layer trees when the run ends
void dump_layer_trees();                           // --dump-layers: print every layer tree (hle_objc.cpp)
void register_uikit();
// Mouse -> touch input (input.cpp)
struct GlGeometry { bool valid = false; int winW = 0, winH = 0, vpX = 0, vpY = 0, vpW = 0, vpH = 0, drawW = 0, drawH = 0; uint32_t view = 0; };
GlGeometry gl_geometry();                          // window/viewport/drawable sizes and the view that owns the OpenGL layer (gl_backend.cpp)
void register_input();
void input_pump_sdl();                             // drain SDL events into the touch queue (also handles window close)
void input_deliver(Cpu* c);                        // send queued touches to the game's view; called from the run loop
void input_tick(int frame);                        // push scripted (--inject) events due at this timer firing
void input_inject_parse(const std::string& spec);
void input_script_moves(const std::string& spec, bool raw);   // --move / --tilt
void input_set_tilt_model(const std::string& spec);           // --tilt-model
void input_accel_tick(Cpu* c, double vnow);                   // deliver UIAcceleration samples due at this time
extern bool g_traceTouch;                          // runner --trace-touch
extern bool g_realtime;                            // runner --realtime: pace timers to the wall clock instead of fast-forwarding
// OpenGL ES 1.1 -> desktop GL backend and EAGL (gl_backend.cpp)
void register_cf();                                                  // remaining CoreFoundation string/URL/HTTP functions (hle_cf.cpp)
void register_coreaudio();                                           // ExtAudioFile*, AudioFile*, AudioQueue* (coreaudio_backend.cpp)
void aq_tick(Cpu* c, double vnow);
void register_ui_controls();                                           // ui_controls.cpp: UIControl/UISlider/UISwitch/UILabel + loadNibNamed:
void movie_tick(Cpu* c, double vnow);                                 // run loop: advance a playing cutscene (video_player.cpp)
bool movie_active(); bool movie_request_skip();                         // input.cpp routes clicks/keys to a playing cutscene                                   // run loop: retire played AudioQueue buffers, call the game's refill callback
void register_gl();
extern bool g_glRequested;
extern bool g_compositeUI;                                           // runner --no-ui: skip compositing UIKit layers over the OpenGL frame                                           // false: never create a window (GL calls are ignored)
void gl_set_dump(const std::string& dir, int every, int maxFrames);  // write presented frames as PPM files
uint64_t gl_frames_presented();
}
