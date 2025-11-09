/*----------------------------------------------------------------------------
 *  Elevator Control System - Enhanced for RTOS Concepts Demo
 *  Includes:
 *   - Periodic tasks
 *   - Semaphore with timeout
 *   - Message box with timeout
 *   - Priority inheritance (via mutex)
 *   - Simulated priority ceiling (ICPP / OCPP)
 --------------------------------------------------------------------------*/

#include <RTL.h>
#include <LPC23xx.H>
#include "LCD.h"
#include <stdio.h>

/* Task IDs */
OS_TID t_button;
OS_TID t_motor;
OS_TID t_door;
OS_TID t_display;
OS_TID t_logger;
OS_TID t_emergency;
OS_TID t_clock;

/* Event flags */
#define EVT_REQ      0x0001
#define EVT_DOOR_OP  0x0002
#define EVT_DOOR_CL  0x0004
#define EVT_CLOCK    0x0100

/* LEDs */
#define LED_A      0x01
#define LED_B      0x02
#define LED_C      0x04
#define LED_CLK    0x80

/* Shared state */
volatile int current_floor = 1;
volatile int requested_floor = 1;
volatile U8 emergency_flag = 0;

/* Mutex (for priority inheritance) */
OS_MUT mut_lcd;       // LCD access with priority inheritance

/* Semaphore (for protecting shared variable) */
OS_SEM sem_req;

/* Message box (Motor -> Logger communication) */
#define MSGBOX_SIZE 5
void *msgbox[MSGBOX_SIZE];

/* Priority ceiling simulation variable (global flag used by the sim) */
volatile int priority_ceiling_active = 0;

/* ----------------------------------------------------------------------------
 *  Simulation helpers for ICPP / OCPP
 *  - This is a user-space simulation of ceiling protocols that wraps the real
 *    lcd mutex (os_mut). It does NOT modify kernel internals. The purpose is
 *    to demonstrate protocol behavior in the demo.
 * ----------------------------------------------------------------------------*/

/* Lock modes for the LCD resource — change at top to pick a protocol */
#define LCD_LOCK_NONE 0
#define LCD_LOCK_ICPP 1
#define LCD_LOCK_OCPP 2

/* Change this macro to switch protocol for LCD:
   LCD_LOCK_NONE  -> plain os_mut (no ceiling)
   LCD_LOCK_ICPP  -> Immediate Ceiling Priority Protocol simulated
   LCD_LOCK_OCPP  -> Original Ceiling Priority Protocol simulated
*/
#define LOCK_MODE LCD_LOCK_ICPP

/* We'll keep a small mapping of created task IDs to their base priorities so
   the simulation can determine which task is 'higher' or 'lower'. Higher
   numerical value = higher priority in this demo (consistent with init).
*/
#define MAX_TASKS 12
typedef struct {
  OS_TID tid;
  int base_prio;
} TaskPrioEntry;

static TaskPrioEntry task_prio_table[MAX_TASKS];
static int task_prio_table_count = 0;

/* Add mapping after task creation */
static void register_task_prio(OS_TID tid, int prio) {
  if (task_prio_table_count < MAX_TASKS) {
    task_prio_table[task_prio_table_count].tid = tid;
    task_prio_table[task_prio_table_count].base_prio = prio;
    task_prio_table_count++;
  }
}

/* Lookup base priority for a TID; returns -1 if not found */
static int get_task_base_prio(OS_TID tid) {
  int i;
  for (i = 0; i < task_prio_table_count; ++i) {
    if (task_prio_table[i].tid == tid) return task_prio_table[i].base_prio;
  }
  return -1;
}

/* Simulated resource descriptor (we may add more resources later) */
typedef struct {
  int ceiling;      /* ceiling priority assigned to this resource (static) */
  OS_TID owner;     /* current owner (or 0 if none) */
} SimResource;

/* One simulated resource: the LCD (uses mut_lcd under the hood) */
/* We'll pick a ceiling equal to door priority (3) as an example. */
static SimResource sim_lcd = { 3, 0 };

/* Get current task id */
static OS_TID current_task(void) {
  return os_tsk_self();
}

/* -------------------------
   ICPP wrappers for LCD
   -------------------------
   ICPP: when a task acquires the resource it is immediately boosted to the
   resource's ceiling priority for the duration of the lock. Other tasks
   whose base priority is below the ceiling should not preempt.
   (We simulate by blocking lower-base-priority tasks from trying to acquire
   the LCD while priority_ceiling_active is set.)
*/
static void lcd_lock_icpp(void) {
  OS_TID self = current_task();
  int base = get_task_base_prio(self);

  /* Wait until no other task is holding the resource OR until we can acquire:
     If someone else owns it, just wait on the underlying mutex — keep it simple.
     To simulate immediate ceiling, set the global ceiling marker before taking
     the actual mutex so other tasks will observe the ceiling and avoid entering.
  */
  while (1) {
    /* If another owner exists, just wait on the real mutex (it will block). */
    if (sim_lcd.owner != 0 && sim_lcd.owner != self) {
      /* Wait for underlying mutex; this also preserves real mut priority inheritance */
      os_mut_wait(&mut_lcd, 0xffff);
      /* We got the real mutex — but double-check ownership semantics and set owner. */
      sim_lcd.owner = self;
      priority_ceiling_active = sim_lcd.ceiling;
      return;
    }

    /* No owner right now: attempt to claim by marking ceiling then acquiring mutex. */
    /* First, ensure that we don't violate the protocol by another task already
       indicating a ceiling. If so, wait a tick and retry. */
    if (priority_ceiling_active != 0) {
      /* someone else is effectively at ceiling; wait and retry */
      os_dly_wait(1);
      continue;
    }

    /* Immediately indicate the system ceiling so other tasks will hold off */
    priority_ceiling_active = sim_lcd.ceiling;

    /* Now get the actual mutex (this will use the RTOS mutex with priority inheritance) */
    os_mut_wait(&mut_lcd, 0xffff);
    /* set owner */
    sim_lcd.owner = self;
    /* successfully acquired */
    return;
  }
}

static void lcd_unlock_icpp(void) {
  OS_TID self = current_task();
  /* release ownership and underlying mutex, then clear simulated ceiling */
  if (sim_lcd.owner == self) {
    sim_lcd.owner = 0;
    os_mut_release(&mut_lcd);
    priority_ceiling_active = 0;
  } else {
    /* defensive: if we don't own it, just try to release the mutex if held */
    os_mut_release(&mut_lcd);
    priority_ceiling_active = 0;
  }
}

/* -------------------------
   OCPP wrappers for LCD
   -------------------------
   OCPP: resource has a static ceiling; any task with base priority lower than
   the resource ceiling is not allowed to lock the resource while it is
   conceptually 'protected' (i.e., if acquiring it would violate rules).
   We simulate by refusing/blocking tasks with base priority < ceiling.
*/
static void lcd_lock_ocpp(void) {
  OS_TID self = current_task();
  int base = get_task_base_prio(self);

  /* If base priority < resource ceiling, block until resource free (simulate) */
  while (1) {
    /* If resource currently owned, just block on real mutex */
    if (sim_lcd.owner != 0 && sim_lcd.owner != self) {
      os_mut_wait(&mut_lcd, 0xffff);
      sim_lcd.owner = self;
      return;
    }

    /* No owner right now: check base priority */
    if (base < sim_lcd.ceiling) {
      /* We're a lower-priority task than the ceiling — we must wait until the
         resource becomes free and the ceiling is not active. */
      os_dly_wait(1);
      continue;
    }

    /* We are high enough to acquire: take the underlying mutex */
    os_mut_wait(&mut_lcd, 0xffff);
    sim_lcd.owner = self;
    return;
  }
}

static void lcd_unlock_ocpp(void) {
  OS_TID self = current_task();
  if (sim_lcd.owner == self) {
    sim_lcd.owner = 0;
    os_mut_release(&mut_lcd);
  } else {
    /* defensive fallback */
    os_mut_release(&mut_lcd);
  }
}

/* -------------------------
   Generic wrapper used by tasks
   -------------------------*/
static void lcd_lock(void) {
#if (LOCK_MODE == LCD_LOCK_NONE)
  os_mut_wait(&mut_lcd, 0xffff);
#elif (LOCK_MODE == LCD_LOCK_ICPP)
  lcd_lock_icpp();
#elif (LOCK_MODE == LCD_LOCK_OCPP)
  lcd_lock_ocpp();
#else
  os_mut_wait(&mut_lcd, 0xffff);
#endif
}

static void lcd_unlock(void) {
#if (LOCK_MODE == LCD_LOCK_NONE)
  os_mut_release(&mut_lcd);
#elif (LOCK_MODE == LCD_LOCK_ICPP)
  lcd_unlock_icpp();
#elif (LOCK_MODE == LCD_LOCK_OCPP)
  lcd_unlock_ocpp();
#else
  os_mut_release(&mut_lcd);
#endif
}

/* Forward declarations */
__task void button_task (void);
__task void motor_task  (void);
__task void door_task   (void);
__task void display_task(void);
__task void logger_task (void);
__task void emergency_task (void);
__task void clock (void);
__task void init (void);

/* ----------------------------------------------------------------------------
 * Signal clock LED
 * --------------------------------------------------------------------------*/
void signal_clock (void) {
  os_evt_set (EVT_CLOCK, t_clock);
  os_dly_wait (20);
  os_evt_set (EVT_CLOCK, t_clock);
  os_dly_wait (20);
}

/* ----------------------------------------------------------------------------
 *  Task: ButtonTask - user requests (periodic)
 * --------------------------------------------------------------------------*/
__task void button_task (void) {
  for (;;) {
    os_sem_wait (&sem_req, 0xffff);
    requested_floor = (requested_floor % 3) + 1;
    os_sem_send (&sem_req);

    os_evt_set (EVT_REQ, t_motor);
    signal_clock();
    os_dly_wait (500);
  }
}

/* ----------------------------------------------------------------------------
 *  Task: MotorTask - moves elevator and sends logs
 * --------------------------------------------------------------------------*/
__task void motor_task (void) {
  U32 evt;
  int local_req;
  char buf[32];
  char log_msg[32];

  for (;;) {
    os_evt_wait_and (EVT_REQ, 0xffff);

    os_sem_wait (&sem_req, 0xffff);
    local_req = requested_floor;
    os_sem_send (&sem_req);

    if (emergency_flag) continue;

    while (current_floor != local_req && !emergency_flag) {
      if (local_req > current_floor) current_floor++;
      else current_floor--;

      FIO2CLR = (LED_A | LED_B | LED_C);
      if (current_floor == 1) FIO2SET = LED_A;
      else if (current_floor == 2) FIO2SET = LED_B;
      else if (current_floor == 3) FIO2SET = LED_C;

      os_dly_wait (100);
    }

    os_evt_set (EVT_DOOR_OP, t_door);
    evt = os_evt_wait_and (EVT_DOOR_CL, 300);

    /* Use LCD wrapper (ICPP/OCPP/None chosen by LOCK_MODE) */
    lcd_lock();
    if ((evt & EVT_DOOR_CL) == 0) {
      LCD_cls();
      LCD_puts((U8*)"Motor: Door timeout");
    } else {
      sprintf(buf, "Arrived F:%d", current_floor);
      LCD_cls();
      LCD_puts((U8*)buf);
    }
    lcd_unlock();

    /* Send message to logger with timeout */
    sprintf(log_msg, "Motor reached floor %d", current_floor);
    if (os_mbx_send(&msgbox, (void*)log_msg, 50) != OS_R_OK) {
      /* timeout: logger busy */
      lcd_lock();
      LCD_cls();
      LCD_puts((U8*)"Logger busy...");
      lcd_unlock();
    }
  }
}

/* ----------------------------------------------------------------------------
 *  Task: DoorTask - open and close doors
 * --------------------------------------------------------------------------*/
__task void door_task (void) {
  for (;;) {
    os_evt_wait_and (EVT_DOOR_OP, 0xffff);

    lcd_lock();
    LCD_cls();
    LCD_puts((U8*)"Door: Opening...");
    lcd_unlock();

    os_dly_wait (150);

    lcd_lock();
    LCD_cls();
    LCD_puts((U8*)"Door: Closing...");
    lcd_unlock();

    os_dly_wait (80);
    os_evt_set (EVT_DOOR_CL, t_motor);
  }
}

/* ----------------------------------------------------------------------------
 *  Task: DisplayTask - periodic LCD update
 * --------------------------------------------------------------------------*/
__task void display_task (void) {
  char line[32];
  for (;;) {
    lcd_lock();
    sprintf(line, "Floor:%d Req:%d", current_floor, requested_floor);
    LCD_cls();
    LCD_puts((U8*)line);
    lcd_unlock();
    os_dly_wait (100);
  }
}

/* ----------------------------------------------------------------------------
 *  Task: LoggerTask - receives messages with timeout
 * --------------------------------------------------------------------------*/
__task void logger_task (void) {
  void *msg;
  for (;;) {
    if (os_mbx_wait(&msgbox, &msg, 100) == OS_R_OK) {
      lcd_lock();
      LCD_gotoxy(1,2);
      LCD_puts((U8*)"Log:");
      LCD_puts((U8*)msg);
      lcd_unlock();
    } else {
      /* timeout waiting for message */
      os_dly_wait(50);
    }
  }
}

/* ----------------------------------------------------------------------------
 *  Task: EmergencyTask - preempts others when emergency occurs
 * --------------------------------------------------------------------------*/
__task void emergency_task (void) {
  for (;;) {
    if (emergency_flag) {
      lcd_lock();
      LCD_cls();
      LCD_puts((U8*)"!!! EMERGENCY !!!");
      lcd_unlock();
      while (emergency_flag) os_dly_wait(50);
    }
    os_dly_wait(20);
  }
}

/* ----------------------------------------------------------------------------
 *  Task: Clock - heartbeat LED
 * --------------------------------------------------------------------------*/
__task void clock (void) {
  for (;;) {
    os_evt_wait_and (EVT_CLOCK, 0xffff);
    FIO2SET = LED_CLK;
    os_dly_wait (8);
    FIO2CLR = LED_CLK;
  }
}

/* ----------------------------------------------------------------------------
 *  Init Task - setup semaphores, mutex, message box, register priorities
 * --------------------------------------------------------------------------*/
__task void init (void) {
  FIO2DIR  = 0x000000FF;
  FIO2MASK = 0x00000000;
  FIO2PIN  = 0x00000000;
  PINSEL10 = 0;

  os_sem_init (&sem_req, 1);
  os_mut_init (&mut_lcd);            // enables priority inheritance
  os_mbx_init (&msgbox, MSGBOX_SIZE);

  /* Priority ceiling simulation:
     Assume DoorTask temporarily runs at ceiling when controlling door
     (we set sim_lcd.ceiling = 3 above). This is just the example ceiling.
  */
  priority_ceiling_active = 0; /* start inactive */

  /* Create tasks and register their base priorities in our table */
  t_button    = os_tsk_create (button_task, 1);
  register_task_prio(t_button, 1);

  t_motor     = os_tsk_create (motor_task, 2);
  register_task_prio(t_motor, 2);

  t_door      = os_tsk_create (door_task, 3);   // higher priority (ceiling)
  register_task_prio(t_door, 3);

  t_display   = os_tsk_create (display_task, 0);
  register_task_prio(t_display, 0);

  t_logger    = os_tsk_create (logger_task, 0);
  register_task_prio(t_logger, 0);

  t_emergency = os_tsk_create (emergency_task, 4); // highest
  register_task_prio(t_emergency, 4);

  t_clock     = os_tsk_create (clock, 0);
  register_task_prio(t_clock, 0);

  FIO2CLR = (LED_A | LED_B | LED_C | LED_CLK);
  FIO2SET = LED_A;

  /* Initialize LCD under the chosen wrapper so the protocol is exercised */
  lcd_lock();
  LCD_init();
  LCD_cur_off();
  LCD_cls();
  LCD_puts((U8*)"Elevator System");
  lcd_unlock();

  os_evt_set (EVT_REQ, t_motor);
  os_tsk_delete_self ();
}

/* ----------------------------------------------------------------------------
 *  Main
 * --------------------------------------------------------------------------*/
int main (void) {
  U32 volatile start;
  for (start = 0; start < 1000000; start++) {;}
  os_sys_init (init);
}
