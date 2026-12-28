#pragma once

typedef struct register_frame register_frame_t;

#define IM_MAX_HANDLERS 256

namespace kernel::hal {

class interrupt_manager {
   public:
    using Handler = bool (*)(register_frame_t*);

    void register_interrupt(unsigned int id, Handler handler);
    void clear_handler(unsigned int id);
    void dispatch_interrupt(unsigned int id, register_frame_t* registers);

   private:
    Handler handlers[IM_MAX_HANDLERS]{};
};

}  // namespace kernel::hal

extern kernel::hal::interrupt_manager g_interrupt_manager;
