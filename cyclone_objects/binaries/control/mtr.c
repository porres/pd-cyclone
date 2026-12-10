/* Copyright (c) 2003-2005 krzYszcz and others.
 * For information on usage and redistribution, and for a DISCLAIMER OF ALL
 * WARRANTIES, see the file, "LICENSE.txt," in this distribution.  */

// CHECKME undocumented: readbinbuf, writebinbuf (a clipboard-like thing?)

// Derek Kwan 2016 - changing mtrack_list to mtrack_anything, fixing issues with first elts interpreted as selectors, changing mtrack_float and mtrack_symbol to feed through mtrack_anything, changing mtrack_donext to treat everything as a list

// Porres 2023 started adding MAX 7 stuff; Matt did 'embed'

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "m_pd.h"
#include <common/api.h>
#include <common/shared.h>
#include <common/file.h>

#define MTR_C74MAXTRACKS    64
#define MTR_FILEBUFSIZE     4096
#define MTR_FILEMAXCOLUMNS  78

enum { MTR_STEPMODE, MTR_RECMODE, MTR_PLAYMODE };

typedef struct _mtrack{
    t_pd           tr_pd;
    struct _mtr   *tr_owner;
    int            tr_id;
    int            tr_listed;
    int            tr_mode;
    int            tr_muted;
    int            tr_loop;
    int            tr_restarted;
    t_atom        *tr_atdelta;
    int            tr_ixnext;
    t_binbuf      *tr_binbuf;
    float          tr_tempo;
    float          tr_sel_start;
    float          tr_sel_end;
    float          tr_playat;     // pending one-shot start (0..1), < 0 = none
    float          tr_runstart;   // start position latched for the current run
    float          tr_length;
    double         tr_prevtime;   // record timestamp only (no longer used for playback)
    double         tr_basepos;    // unscaled track position (ms) at tr_basetime
    double         tr_basetime;   // logical time (system units) of the last rebase
    double         tr_duetime;    // ideal absolute logical time of tr_target
    double         tr_target;     // unscaled position the clock is armed for
    int            tr_armed;      // clock is pending on tr_target
    double         tr_playtime;
    double         tr_trackdur;
    t_clock       *tr_clock;
    t_outlet      *tr_trackout;
    t_outlet      *tr_mainout;
    t_file  *tr_filehandle;
}t_mtrack;

typedef void (*t_mtrackfn)(t_mtrack *tp);

typedef struct _mtr{
    t_object   x_ob;
    t_canvas  *x_cnv;
    int        x_ntracks;
    int        x_embed;
    int        x_loop;
    t_float    x_speed;
    double     x_maxdur;
    t_mtrack **x_tracks;
    t_file    *x_filehandle;
}t_mtr;

static t_class *mtrack_class;
static t_class *mtr_class;

static void mtrack_play(t_mtrack *tp);
static void mtrack_playatms(t_mtrack *tp, t_floatarg f);
static double mtrack_getduration(t_mtrack *tp);

static void mtr_updatemaxdur(t_mtr *x){
    double maxdur = 0.;
    for(int i = 0; i < x->x_ntracks; i++){
        t_mtrack *tp = x->x_tracks[i];
        if(!tp)
            continue;
        double d = tp->tr_length > 0. ? tp->tr_length : mtrack_getduration(tp);
        if(d > maxdur)
            maxdur = d;
    }
    x->x_maxdur = maxdur;
}

/* ---- shared-timeline scheduling ----
   Each playing track keeps a map from logical time to its unscaled position
   (ms):  pos(t) = tr_basepos + since(tr_basetime) / scale,
   scale = x_speed * tr_tempo (real ms per unscaled ms).  Pending clocks are
   armed on an absolute unscaled target (tr_target) whose ideal absolute due
   time (tr_duetime) is stored.  When a clock fires, the track snaps to the
   IDEAL (target, duetime) pair, never to the time the callback happened to
   run, so scheduler lateness cannot accumulate.  A speed change re-bases
   every track under the old scale and re-arms under the new one. */
static double mtrack_scale(t_mtrack *tp){
    return (double)tp->tr_owner->x_speed * (double)tp->tr_tempo;
}

static double mtrack_msunits(double ms){  // ms -> logical time units
    return clock_getsystimeafter(ms) - clock_getlogicaltime();
}

static double mtrack_pos(t_mtrack *tp){  // unscaled position right now
    return tp->tr_basepos + clock_gettimesince(tp->tr_basetime) / mtrack_scale(tp);
}

static void mtrack_setbase(t_mtrack *tp, double pos, double time){
    tp->tr_basepos = pos;
    tp->tr_basetime = time;
}

static void mtrack_arm(t_mtrack *tp, double target){  // fire when position reaches 'target'
    tp->tr_target = target;
    tp->tr_duetime = tp->tr_basetime
        + mtrack_msunits((target - tp->tr_basepos) * mtrack_scale(tp));
    tp->tr_armed = 1;
    clock_set(tp->tr_clock, tp->tr_duetime);  // absolute; Pd clamps past times to "now"
}

static void mtrack_prescale(t_mtrack *tp){  // call BEFORE changing speed/tempo
    if(tp->tr_mode == MTR_PLAYMODE)
        mtrack_setbase(tp, mtrack_pos(tp), clock_getlogicaltime());
}

static void mtrack_postscale(t_mtrack *tp){  // call AFTER changing speed/tempo
    if(tp->tr_mode == MTR_PLAYMODE && tp->tr_armed)
        mtrack_arm(tp, tp->tr_target);
}

static void mtrack_donext(t_mtrack *tp){
 if(tp->tr_ixnext < 0)
     goto endoftrack;
 if(tp->tr_ixnext == 0 && !tp->tr_atdelta){  // start of track (play or step): reset selection clock
     tp->tr_trackdur = mtrack_getduration(tp);
     tp->tr_playtime = 0.;
     {
         int nn = binbuf_getnatom(tp->tr_binbuf);
         t_atom *v = (nn > 0) ? binbuf_getvec(tp->tr_binbuf) : 0;
         double lead = (v && v->a_type == A_FLOAT && v->a_w.w_float > 0.)
                       ? v->a_w.w_float : 0.;
         double dur = tp->tr_length > 0. ? tp->tr_length : tp->tr_trackdur;
         double span = dur - lead;
         tp->tr_runstart = tp->tr_playat >= 0.
             ? (double)tp->tr_playat * dur
             : (tp->tr_sel_start > 0. ? lead + (double)tp->tr_sel_start * span : 0.);
     }
     tp->tr_playat = -1.;
     mtrack_setbase(tp, tp->tr_runstart, tp->tr_basetime);  // new run origin, same ideal time (loop-safe)
 }
 while(1){
     int natoms = binbuf_getnatom(tp->tr_binbuf);
     int ixmess = tp->tr_ixnext;
     t_atom *atmess;
//        int last_item = (ixmess >= (natoms - 2));
     if(ixmess >= natoms)
         goto endoftrack;
     atmess = binbuf_getvec(tp->tr_binbuf) + ixmess;
     while(atmess->a_type == A_SEMI){
         if(++ixmess >= natoms)
             goto endoftrack;
         atmess++;
     }
     if(!tp->tr_atdelta && atmess->a_type == A_FLOAT){  // delta atom
         float delta = atmess->a_w.w_float;
         if(delta < 0.)
             delta = 0.;
         double newtime = tp->tr_playtime + delta;  // absolute time of this event (ms)
         t_atom *at0 = binbuf_getvec(tp->tr_binbuf);  // selection spans first event .. last event
         double lead = (at0->a_type == A_FLOAT && at0->a_w.w_float > 0.) ? at0->a_w.w_float : 0.;
         double dur = tp->tr_length > 0. ? tp->tr_length : tp->tr_trackdur;
         double span = dur - lead;
         double selstart = tp->tr_runstart;
         double selend = lead + tp->tr_sel_end * span;
         int first = (tp->tr_playtime < selstart);  // first event inside the selection
         if((tp->tr_sel_end < 1. || tp->tr_length > 0.) && newtime > selend)
             goto endoftrack;  // past selection end
         if(newtime < selstart){  // before selection start: skip delta + message silently
             int ixskip = ixmess + 1;
             while(ixskip < natoms && (binbuf_getvec(tp->tr_binbuf) + ixskip)->a_type != A_SEMI)
                 ixskip++;
             tp->tr_playtime = newtime;
             tp->tr_ixnext = ixskip;
             continue;
         }
         if(first)
             delta = newtime - selstart;  // first event waits only until its own time
         tp->tr_playtime = newtime;
         tp->tr_atdelta = atmess;
         tp->tr_ixnext = ixmess + 1;
         if(tp->tr_mode == MTR_PLAYMODE){
             mtrack_arm(tp, tp->tr_playtime);  // absolute target on the shared timeline
         }
         else if(ixmess < 2 || first)  // LATER rethink
             continue;  // CHECKED first delta skipped
         else{  // CHECKED this is not blocked with the muted flag
             t_atom at[2];
             SETFLOAT(&at[0], tp->tr_id);
             SETFLOAT(&at[1], delta);
             outlet_list(tp->tr_mainout, 0, 2, at);
         }
         return;
     }
     else{  // message beginning
         int wasrestarted = tp->tr_restarted;  // LATER rethink
         int ixnext = ixmess + 1;
         t_atom *atnext = atmess + 1;
         while(ixnext < natoms && atnext->a_type != A_SEMI)
             ixnext++, atnext++;
         tp->tr_restarted = 0;
         if(!tp->tr_muted){
             int ac = ixnext - ixmess;
//                if(!last_item){ // for length set
                 if(atmess->a_type == A_FLOAT)
                     outlet_list(tp->tr_trackout, &s_list, ac, atmess);
                 else if(atmess->a_type == A_SYMBOL)
                     outlet_anything(tp->tr_trackout, atmess->a_w.w_symbol, ac-1, atmess+1);
             }
//            }
         tp->tr_atdelta = 0;
         tp->tr_ixnext = ixnext;
         if(tp->tr_restarted)
             return;
         tp->tr_restarted = wasrestarted;
     }
 }
endoftrack:
 if(tp->tr_mode == MTR_PLAYMODE)
     tp->tr_ixnext = 0;   // ready to go in step mode after play
 else{
     if(tp->tr_ixnext > 0){
         t_atom at[2];
         SETFLOAT(&at[0], tp->tr_id);
         SETFLOAT(&at[1], -1.);  // CHECKED eot marker
         outlet_list(tp->tr_mainout, 0, 2, at);
     }
     tp->tr_ixnext = -1;  // CHECKED no loop-over
 }
 tp->tr_atdelta = 0;
 tp->tr_prevtime = 0.;
 if(tp->tr_loop){  // loop: restart from the next tick instead of recursing into mtrack_play
     double target;
     if(tp->tr_mode != MTR_PLAYMODE)  // step-mode loop: position = last event
         mtrack_setbase(tp, tp->tr_playtime, clock_getlogicaltime());
     if(tp->tr_length > 0.)  // tail wait is a target on the same timeline; a track whose last
         target = tp->tr_playtime > tp->tr_length ? tp->tr_playtime : tp->tr_length;  // event is at/after length restarts with NO extra gap
     else
         target = mtrack_pos(tp) + 1. / mtrack_scale(tp);  // no length: 1 ms real, as originally
     tp->tr_ixnext = 0;
     tp->tr_playtime = 0.;
     tp->tr_mode = MTR_PLAYMODE;
     mtrack_arm(tp, target);
 }
 else
     tp->tr_mode = MTR_STEPMODE;
}

/*static void mtrack_donext(t_mtrack *tp){
    if(tp->tr_ixnext < 0){
        post("mtr[%d]: ixnext < 0 → endoftrack", tp->tr_id);
        goto endoftrack;
    }

    while(1){
        int natoms = binbuf_getnatom(tp->tr_binbuf);
        int ixmess = tp->tr_ixnext;
        t_atom *atmess;

        if(ixmess >= natoms){
            post("mtr[%d]: ixmess >= natoms → endoftrack", tp->tr_id);
            goto endoftrack;
        }

        atmess = binbuf_getvec(tp->tr_binbuf) + ixmess;

        while(atmess->a_type == A_SEMI){
            if(++ixmess >= natoms){
                post("mtr[%d]: reached natoms while skipping SEMI → endoftrack", tp->tr_id);
                goto endoftrack;
            }
            atmess++;
        }

        if(!tp->tr_atdelta && atmess->a_type == A_FLOAT){

            float delta = atmess->a_w.w_float;
            if(delta < 0.)
                delta = 0.;
            
            if((atmess+1)->a_type == A_FLOAT){
                post("data is --------------> %f", atom_getfloat(atmess+1));
            }


            double prevtime = tp->tr_playtime;
            double newtime  = prevtime + delta;

            double selstart = tp->tr_sel_start * tp->tr_trackdur;
            double selend   = tp->tr_sel_end   * tp->tr_trackdur;

            post("mtr[%d]: ---- DELTA ----", tp->tr_id);
            post("  raw delta = %f", delta);
            post("  prevtime  = %f", prevtime);
            post("  newtime   = %f", newtime);
            post("  selstart  = %f", selstart);
            post("  selend    = %f", selend);

            // entirely before selection
            if(newtime < selstart){
                post("  skipping (before selection)");
                tp->tr_playtime = newtime;
                tp->tr_ixnext = ixmess + 1;
                continue;
            }

            // entirely after selection
            if(prevtime >= selend){
                post("  prevtime >= selend → endoftrack");
                goto endoftrack;
            }

            // trim beginning
            if(prevtime < selstart && newtime > selstart){
                double olddelta = delta;
                delta = newtime - selstart;
                tp->tr_playtime = selstart;
                post("  trimmed at start: old=%f new=%f", olddelta, delta);
            }
            else{
                tp->tr_playtime = newtime;
            }

            // trim end
            if(tp->tr_playtime >= selend){
                double olddelta = delta;
                delta = selend - prevtime;
                tp->tr_playtime = selend;
                post("  trimmed at end: old=%f new=%f", olddelta, delta);
            }

            post("  final delta scheduled = %f", delta);
            post("  updated playtime = %f", tp->tr_playtime);

            tp->tr_atdelta = atmess;
            tp->tr_ixnext = ixmess + 1;

            float speed = tp->tr_owner->x_speed * tp->tr_tempo;

            if(tp->tr_mode == MTR_PLAYMODE){
                double delay = delta * speed;
                post("  clock_delay = %f (speed=%f)", delay, speed);
                clock_delay(tp->tr_clock,
                    tp->tr_clockdelay = delay);
                tp->tr_prevtime = clock_getlogicaltime();
            }
            else if(ixmess < 2){
                post("  stepmode first delta skip");
                continue;
            }
            else{
                t_atom at[2];
                SETFLOAT(&at[0], tp->tr_id);
                SETFLOAT(&at[1], delta);
                outlet_list(tp->tr_mainout, 0, 2, at);
            }

            return;
        }
        else{
            int wasrestarted = tp->tr_restarted;
            int ixnext = ixmess + 1;
            t_atom *atnext = atmess + 1;

            while(ixnext < natoms && atnext->a_type != A_SEMI)
                ixnext++, atnext++;

            tp->tr_restarted = 0;

            post("mtr[%d]: ---- MESSAGE ---- (ix=%d)", tp->tr_id, ixmess);

            if(!tp->tr_muted){
                int ac = ixnext - ixmess;

                if(atmess->a_type == A_FLOAT)
                    outlet_list(tp->tr_trackout, &s_list, ac, atmess);
                else if(atmess->a_type == A_SYMBOL)
                    outlet_anything(tp->tr_trackout,
                        atmess->a_w.w_symbol,
                        ac-1, atmess+1);
            }

            tp->tr_atdelta = 0;
            tp->tr_ixnext = ixnext;

            if(tp->tr_restarted){
                post("  restarted during message");
                return;
            }

            tp->tr_restarted = wasrestarted;
        }
    }

endoftrack:

    post("mtr[%d]: **** END OF TRACK ****", tp->tr_id);

    if(tp->tr_mode == MTR_PLAYMODE)
        tp->tr_ixnext = 0;
    else{
        if(tp->tr_ixnext > 0){
            t_atom at[2];
            SETFLOAT(&at[0], tp->tr_id);
            SETFLOAT(&at[1], -1.);
            outlet_list(tp->tr_mainout, 0, 2, at);
        }
        tp->tr_ixnext = -1;
    }

    tp->tr_atdelta = 0;
    tp->tr_prevtime = 0.;
    tp->tr_playtime = 0.;
    tp->tr_mode = MTR_STEPMODE;

    if(tp->tr_loop){
        post("  looping → restarting");
        mtrack_play(tp);
    }
}*/

static void mtrack_tick(t_mtrack *tp){
    if(tp->tr_mode == MTR_PLAYMODE){
        if(tp->tr_armed){  // snap to the ideal position: no error accumulation
            mtrack_setbase(tp, tp->tr_target, tp->tr_duetime);  // ideal, not actual, time
            tp->tr_armed = 0;
        }
        mtrack_donext(tp);
    }
}

static double mtrack_getduration(t_mtrack *tp){
    int natoms = binbuf_getnatom(tp->tr_binbuf);
    t_atom *ap = binbuf_getvec(tp->tr_binbuf);
    double total = 0;
    int first = 1;
    while(natoms--){
        if(ap->a_type == A_FLOAT && first){
            first = 0;
            total += ap->a_w.w_float;
        }
        if(ap->a_type == A_SEMI)
            first = 1;
        ap++;
    }
    return(total);
}

/* dump: print each block's absolute time and payload.  Debug helper. */
static void mtrack_dump(t_mtrack *tp){
    int natoms = binbuf_getnatom(tp->tr_binbuf);
    t_atom *vec = binbuf_getvec(tp->tr_binbuf);
    double abstime = 0.;
    int i = 0, block = 0;
    while(i < natoms){
        int s, e, j;
        while(i < natoms && vec[i].a_type == A_SEMI)
            i++;
        if(i >= natoms)
            break;
        s = i;
        e = s + 1;
        while(e < natoms && vec[e].a_type != A_SEMI)
            e++;
        if(vec[s].a_type == A_FLOAT && vec[s].a_w.w_float > 0.)
            abstime += vec[s].a_w.w_float;
        startpost("[mtr %d] block %d: t=%g  ", tp->tr_id, block, abstime);
        for(j = s + 1; j < e; j++){
            if(vec[j].a_type == A_FLOAT)
                startpost("%g ", vec[j].a_w.w_float);
            else if(vec[j].a_type == A_SYMBOL)
                startpost("%s ", vec[j].a_w.w_symbol->s_name);
        }
        post("");
        block++;
        i = e + 1;
    }
}

static void mtrack_setmode(t_mtrack *tp, int newmode){
    tp->tr_armed = 0;
    if(tp->tr_mode == MTR_PLAYMODE){
        clock_unset(tp->tr_clock);
        tp->tr_ixnext = 0;
    }
    switch(tp->tr_mode = newmode){
        case MTR_STEPMODE:
            break;
        case MTR_RECMODE:
            binbuf_clear(tp->tr_binbuf);
            tp->tr_prevtime = clock_getlogicaltime();
            break;
        case MTR_PLAYMODE:
            tp->tr_atdelta = 0;
            tp->tr_ixnext = 0;
            tp->tr_prevtime = 0.;
            tp->tr_trackdur = mtrack_getduration(tp);
            tp->tr_playtime = 0.;
            mtrack_setbase(tp, 0., clock_getlogicaltime());
            mtrack_donext(tp);
            break;
        default:
            post("[mtr]: bug in mtrack_setmode");
    }
}

static void mtrack_doadd(t_mtrack *tp, int ac, t_atom *av)
{
    if (tp->tr_prevtime > 0.)
    {
    t_binbuf *bb = tp->tr_binbuf;
    t_atom at;
        float elapsed = clock_gettimesince(tp->tr_prevtime);
    SETFLOAT(&at, elapsed);
    binbuf_add(bb, 1, &at);
    binbuf_add(bb, ac, av);
    SETSEMI(&at);
    binbuf_add(bb, 1, &at);
    tp->tr_prevtime = clock_getlogicaltime();
    }
}

static void mtrack_anything(t_mtrack *tp, t_symbol *s, int ac, t_atom *av){
    if(tp->tr_mode == MTR_RECMODE){
        t_atom* at = calloc(ac+1, sizeof(t_atom));
        SETSYMBOL(&at[0], s);
        for(int i = 0; i < ac; i++){
            if((av+i)->a_type == A_FLOAT)
                SETFLOAT(&at[i+1], atom_getfloatarg(i, ac, av));
            else if((av+i)->a_type == A_SYMBOL)
                SETSYMBOL(&at[i+1], atom_getsymbolarg(i, ac, av));
        }
        mtrack_doadd(tp, ac+1, at);
        free(at);
    }
}


static void mtrack_float(t_mtrack *tp, t_float f){
    if(tp->tr_mode == MTR_RECMODE){
        t_atom at;
        SETFLOAT(&at, f);
        mtrack_doadd(tp, 1, &at);
    }
}

static void mtrack_symbol(t_mtrack *tp, t_symbol *s){
    if(tp->tr_mode == MTR_RECMODE){
        t_atom at[2];
        SETSYMBOL(&at[0], gensym("symbol"));
        SETSYMBOL(&at[1], s);
        mtrack_doadd(tp, 2, at);
    }
}

static void mtrack_bang(t_mtrack *tp){
    if(tp->tr_mode == MTR_RECMODE){
        t_atom at[1];
        SETSYMBOL(&at[0], gensym("bang"));
        mtrack_doadd(tp, 1, at);
    }
}

static void mtrack_list(t_mtrack *tp, t_symbol *s, int ac, t_atom *av){
    if(!ac){
        mtrack_bang(tp);
        return;
    }
    if(tp->tr_mode == MTR_RECMODE){
        if(av->a_type == A_FLOAT)
            mtrack_doadd(tp, ac, av);
        else{
            t_atom* at = calloc(ac+1, sizeof(t_atom));
            SETSYMBOL(&at[0], s);
            for(int i = 0; i < ac; i++){
                if((av+i)->a_type == A_FLOAT)
                    SETFLOAT(&at[i+1], atom_getfloatarg(i, ac, av));
                else if((av+i)->a_type == A_SYMBOL)
                    SETSYMBOL(&at[i+1], atom_getsymbolarg(i, ac, av));
            }
            mtrack_doadd(tp, ac+1, at);
            free(at);
        }
    }
}

static void mtrack_record(t_mtrack *tp){
    mtrack_setmode(tp, MTR_RECMODE);
}

static void mtrack_play(t_mtrack *tp){
    mtrack_setmode(tp, MTR_PLAYMODE);
}

/*static void mtrack_setlengthandstop(t_mtrack *tp){
    if(tp->tr_mode == MTR_RECMODE){
        t_atom at;
        SETSYMBOL(&at, gensym("EOT"));
        mtrack_doadd(tp, 1, &at);
    }
    mtrack_setmode(tp, MTR_STEPMODE);
}*/

static void mtrack_stop(t_mtrack *tp){
/*    if(tp->tr_mode == MTR_RECMODE){
        t_atom at;
        SETSYMBOL(&at, gensym("EOT"));
        mtrack_doadd(tp, 1, &at);
    }*/
    mtrack_setmode(tp, MTR_STEPMODE);
}

/* length = total time elapsed since the recording started, including any idle
   time after the last recorded event. tr_prevtime is the timestamp of the last
   event (or of the record start if none yet), so elapsed = sum of the recorded
   deltas + time since tr_prevtime. This must NOT be just mtrack_getduration,
   since that is what playback already falls back to when tr_length is 0, which
   would make this message equivalent to stop. Length is stored in tr_length, no
   EOT marker is added to the binbuf. */
static void mtrack_definelengthandstop(t_mtrack *tp){
    if(tp->tr_mode == MTR_RECMODE){
        double elapsed = mtrack_getduration(tp);
        if(tp->tr_prevtime > 0.)
            elapsed += clock_gettimesince(tp->tr_prevtime);
        tp->tr_length = elapsed > 0 ? elapsed : 0;
    }
    mtrack_setmode(tp, MTR_STEPMODE);
}

static void mtrack_next(t_mtrack *tp){
    if (tp->tr_mode == MTR_STEPMODE)
        mtrack_donext(tp);
}

static void mtrack_rewind(t_mtrack *tp){
    if(tp->tr_mode == MTR_STEPMODE){
        tp->tr_atdelta = 0;
        tp->tr_ixnext = 0;
    }
}

/* CHECKED step and play mode */
static void mtrack_mute(t_mtrack *tp){
    tp->tr_muted = 1;
}

/* CHECKED step and play mode */
static void mtrack_unmute(t_mtrack *tp){
    tp->tr_muted = 0;
}

static void mtrack_clear(t_mtrack *tp){
    binbuf_clear(tp->tr_binbuf);
}

static t_atom *mtrack_getdelay(t_mtrack *tp){
    int natoms = binbuf_getnatom(tp->tr_binbuf);
    if (natoms){
        t_atom *ap = binbuf_getvec(tp->tr_binbuf);
        while (natoms--){
            if (ap->a_type == A_FLOAT)
                return (ap);
                ap++;
        }
        post("[mtr]: bug in mtrack_getdelay");
    }
    return (0);
}

static void mtrack_delay(t_mtrack *tp, t_floatarg f)
{
    t_atom *ap = mtrack_getdelay(tp);
    if (ap)
    ap->a_w.w_float = f;
}

static void mtrack_first(t_mtrack *tp, t_floatarg f)
{
    mtrack_delay(tp, f);  /* CHECKED */
}

static void mtr_doread(t_mtr *x, t_mtrack *target, t_symbol *fname);
static void mtr_dowrite(t_mtr *x, t_mtrack *source, t_symbol *fname);

static void mtrack_readhook(t_pd *z, t_symbol *fname, int ac, t_atom *av){
    ac = 0;
    av = NULL;
    t_mtrack *tp = (t_mtrack *)z;
    mtr_doread(tp->tr_owner, tp, fname);
}

static void mtrack_writehook(t_pd *z, t_symbol *fname, int ac, t_atom *av){
    ac = 0;
    av = NULL;
    t_mtrack *tp = (t_mtrack *)z;
    mtr_dowrite(tp->tr_owner, tp, fname);
}

static void mtrack_read(t_mtrack *tp, t_symbol *s)
{
    if (s && s != &s_)
    mtr_doread(tp->tr_owner, tp, s);
    else  /* CHECKED no default */
    panel_open(tp->tr_filehandle, 0);
}

static void mtrack_write(t_mtrack *tp, t_symbol *s)
{
    if (s && s != &s_)
    mtr_dowrite(tp->tr_owner, tp, s);
    else  /* CHECKED no default */
    panel_save(tp->tr_filehandle,
             canvas_getdir(tp->tr_owner->x_cnv), 0);
}

static void mtr_embed(t_mtr *x, t_floatarg f){
    x->x_embed = (int)(f != 0);
}

static void mtr_speed(t_mtr *x, t_floatarg f){
    if(f < 1e-20)
        f = 1e-20;
    else if(f > 1e20)
        f = 1e20;
    for(int i = 0; i < x->x_ntracks; i++)
        if(x->x_tracks[i])
            mtrack_prescale(x->x_tracks[i]);   // all tracks re-based at the same instant, old scale
    x->x_speed = 1. / f;
    for(int i = 0; i < x->x_ntracks; i++)
        if(x->x_tracks[i])
            mtrack_postscale(x->x_tracks[i]);  // all pending clocks re-armed, new scale
}

static void mtrack_trackspeed(t_mtrack *tp, t_floatarg f){
    if(f < 1e-20)
        f = 1e-20;
    else if(f > 1e20)
        f = 1e20;
    mtrack_prescale(tp);
    tp->tr_tempo = 1. / f;
    mtrack_postscale(tp);
}

static void mtrack_loop(t_mtrack *tp, t_floatarg f){
    tp->tr_loop = (int)(f != 0);
}

static void mtrack_selection(t_mtrack *tp, t_floatarg f1, t_floatarg f2){
    float start = f1 < 0 ? 0 : f1 > 1 ? 1 : f1;
    float end = f2 < 0 ? 0 : f2 > 1 ? 1 : f2;
    if(end == 0){  // e = 0 means whole
        start = 0;
        end = 1;
    }
    if(start >= end)
        return;
    tp->tr_sel_start = start;
    tp->tr_sel_end = end;
}

static void mtrack_playatms(t_mtrack *tp, t_floatarg f){
    double dur = tp->tr_length > 0. ? tp->tr_length : mtrack_getduration(tp);
//    post("dur = %f", dur);
    float frac = dur > 0. ? (t_floatarg)(f / dur) : 0.;
//    post("frac = %f", frac);
    tp->tr_playat = frac < 0 ? 0 : frac > 1 ? 1 : frac;  // one-shot: tr_sel_start/end untouched
    mtrack_play(tp);
}

// playat is proportional to the whole [mtr] duration (max across tracks)
static void mtrack_playat(t_mtrack *tp, t_floatarg f){
    f = f < 0 ? 0 : f > 1 ? 1 : f;
    mtrack_playatms(tp, (t_floatarg)(f * tp->tr_owner->x_maxdur));
}

static void mtrack_length(t_mtrack *tp, t_floatarg f){
    tp->tr_length = f > 0 ? f : 0;
}

/* Shared worker for deleteeventat / cleareventat.  av[0] = absolute time (ms),
   av[1..] = optional criteria, which must match the block payload EXACTLY
   (same count, types and values).  Block layout: delta payload... ;
   The edited contents are built in a temp binbuf and copied back with
   binbuf_add (not binbuf_restore, which would reinterpret symbols such as
   "$1", ";" or "," in the payload).  NOTE: if in PLAYMODE, playback is stopped
   after the edit, since the vector pointer, tr_atdelta and tr_ixnext are
   invalidated by the rewrite.  tr_trackdur is recomputed on the next play. */
static void mtrack_editeventat(t_mtrack *tp, int ac, t_atom *av, int clearonly){
    if(!ac || av->a_type != A_FLOAT)
        return;
    double target = av->a_w.w_float;
    int ncrit = ac - 1;
    t_atom *crit = av + 1;
    int natoms = binbuf_getnatom(tp->tr_binbuf);
    t_atom *vec = binbuf_getvec(tp->tr_binbuf);
    double abstime = 0.;
    int i = 0, edited = 0;
    t_binbuf *tmp = binbuf_new();
    while(i < natoms){
        int s, e, j, match;
        while(i < natoms && vec[i].a_type == A_SEMI){  // pass through empty blocks
            binbuf_add(tmp, 1, vec + i);
            i++;
        }
        if(i >= natoms)
            break;
        s = i;
        e = s + 1;
        while(e < natoms && vec[e].a_type != A_SEMI)
            e++;  // e = index of the closing SEMI (or natoms)
        if(vec[s].a_type == A_FLOAT && vec[s].a_w.w_float > 0.)
            abstime += vec[s].a_w.w_float;
        // tolerance: deltas are stored as floats, the requested time may not be exact
        match = (abstime - target <= 0.001 && target - abstime <= 0.001);
        if(match && ncrit){
            if(e - (s + 1) != ncrit)
                match = 0;
            else for(j = 0; j < ncrit; j++){
                t_atom *a = vec + s + 1 + j, *b = crit + j;
                if(a->a_type != b->a_type ||
                   (a->a_type == A_FLOAT && a->a_w.w_float != b->a_w.w_float) ||
                   (a->a_type == A_SYMBOL && a->a_w.w_symbol != b->a_w.w_symbol)){
                    match = 0;
                    break;
                }
            }
        }
        if(match){
            if(clearonly){
                binbuf_add(tmp, 1, vec + s);  // keep the delta
                if(e < natoms)
                    binbuf_add(tmp, 1, vec + e);  // and the SEMI
            }
            // deleteeventat: skip delta and payload entirely
            edited = 1;
        }
        else
            binbuf_add(tmp, e - s + (e < natoms ? 1 : 0), vec + s);
        i = e + 1;
    }
    if(edited){
        binbuf_clear(tp->tr_binbuf);
        binbuf_add(tp->tr_binbuf, binbuf_getnatom(tmp), binbuf_getvec(tmp));
        if(tp->tr_mode == MTR_PLAYMODE)
            mtrack_setmode(tp, MTR_STEPMODE);  // stop: playback state is stale after the edit
        tp->tr_atdelta = 0;
        tp->tr_ixnext = 0;  // binbuf was rewritten; restart from the top
        mtr_updatemaxdur(tp->tr_owner);
    }
    binbuf_free(tmp);
}

static void mtrack_deleteeventat(t_mtrack *tp, t_symbol *s, int ac, t_atom *av){
    s = NULL;
    mtrack_editeventat(tp, ac, av, 0);
}

static void mtrack_cleareventat(t_mtrack *tp, t_symbol *s, int ac, t_atom *av){
    s = NULL;
    mtrack_editeventat(tp, ac, av, 1);
}

/* addevent <absolute_time_ms> [data...]: inserts a new event at the given
   absolute time.  Since the binbuf stores relative deltas, the delta of the
   block containing the target time is split in two: the new block gets
   (target - block_start) and the old block keeps only (block_end - target).
   A target past the last block is appended.  An event already sitting exactly
   at the target time ends up after the new one.  Built in a temp binbuf and
   copied back with binbuf_add, as in mtrack_editeventat.  NOTE: if in
   PLAYMODE, playback is stopped after the edit (stale playback state). */
static void mtrack_addevent(t_mtrack *tp, t_symbol *s, int ac, t_atom *av){
    s = NULL;
    if(ac < 1 || av->a_type != A_FLOAT)
        return;
    double target = av->a_w.w_float;
    if(target < 0.)
        target = 0.;
    int ndata = ac - 1;
    t_atom *data = av + 1;
    int natoms = binbuf_getnatom(tp->tr_binbuf);
    t_atom *vec = binbuf_getvec(tp->tr_binbuf);
    double abstime = 0.;
    int i = 0, inserted = 0;
    t_binbuf *tmp = binbuf_new();
    while(i < natoms){
        int s0, e0;
        while(i < natoms && vec[i].a_type == A_SEMI){  // pass through empty blocks
            binbuf_add(tmp, 1, vec + i);
            i++;
        }
        if(i >= natoms)
            break;
        s0 = i;
        e0 = s0 + 1;
        while(e0 < natoms && vec[e0].a_type != A_SEMI)
            e0++;  // e0 = index of the closing SEMI (or natoms)
        double delta = (vec[s0].a_type == A_FLOAT && vec[s0].a_w.w_float > 0.)
                       ? vec[s0].a_w.w_float : 0.;
        double block_start = abstime;
        double block_end = abstime + delta;
        if(!inserted && target <= block_end){
            t_atom at;
            float nd = (float)(target - block_start);
            if(nd < 0.f)
                nd = 0.f;
            SETFLOAT(&at, nd);  // new block: delta, payload, SEMI
            binbuf_add(tmp, 1, &at);
            if(ndata)
                binbuf_add(tmp, ndata, data);
            SETSEMI(&at);
            binbuf_add(tmp, 1, &at);
            inserted = 1;
            float rem = (float)(block_end - target);
            if(rem < 0.f)
                rem = 0.f;
            SETFLOAT(&at, rem);  // old block with the reduced delta
            binbuf_add(tmp, 1, &at);
            if(e0 > s0 + 1)
                binbuf_add(tmp, e0 - (s0 + 1), vec + s0 + 1);
            if(e0 < natoms)
                binbuf_add(tmp, 1, vec + e0);
        }
        else
            binbuf_add(tmp, e0 - s0 + (e0 < natoms ? 1 : 0), vec + s0);
        abstime = block_end;
        i = e0 + 1;
    }
    if(!inserted){  // past the last block: append
        t_atom at;
        float nd = (float)(target - abstime);
        if(nd < 0.f)
            nd = 0.f;
        if(natoms && vec[natoms-1].a_type != A_SEMI){  // terminate an unterminated last block
            SETSEMI(&at);
            binbuf_add(tmp, 1, &at);
        }
        SETFLOAT(&at, nd);
        binbuf_add(tmp, 1, &at);
        if(ndata)
            binbuf_add(tmp, ndata, data);
        SETSEMI(&at);
        binbuf_add(tmp, 1, &at);
    }
    binbuf_clear(tp->tr_binbuf);
    binbuf_add(tp->tr_binbuf, binbuf_getnatom(tmp), binbuf_getvec(tmp));
    if(tp->tr_mode == MTR_PLAYMODE)
        mtrack_setmode(tp, MTR_STEPMODE);  // stop: playback state is stale after the edit
    tp->tr_atdelta = 0;
    tp->tr_ixnext = 0;  // binbuf was rewritten; restart from the top
    mtr_updatemaxdur(tp->tr_owner);
    binbuf_free(tmp);
}

static void mtr_calltracks(t_mtr *x, t_mtrackfn fn, t_symbol *s, int ac, t_atom *av){
    (void)s;
    int ntracks = x->x_ntracks;
    t_mtrack **tpp = x->x_tracks;
    if(ac){ // FIXME: CHECKED tracks called in the order of being mentioned (without duplicates)
        while(ntracks--)
            (*tpp++)->tr_listed = 0;
        while(ac--){ // CHECKED silently ignoring out-of-bounds and non-ints
            if(av->a_type == A_FLOAT){
                int id = (int)av->a_w.w_float - 1;  // CHECKED 1-based
                if(id >= 0 && id < x->x_ntracks)
                    x->x_tracks[id]->tr_listed = 1;
            }
            av++;
        }
        ntracks = x->x_ntracks;
        tpp = x->x_tracks;
        while(ntracks--){
            if((*tpp)->tr_listed)
                fn(*tpp);
            tpp++;
        }
    }
    else while(ntracks--)
        fn(*tpp++);
}

static void mtr_record(t_mtr *x, t_symbol *s, int ac, t_atom *av){
    mtr_calltracks(x, mtrack_record, s, ac, av);
}

static void mtr_play(t_mtr *x, t_symbol *s, int ac, t_atom *av){
    mtr_calltracks(x, mtrack_play, s, ac, av);
}

static void mtr_stop(t_mtr *x, t_symbol *s, int ac, t_atom *av){
    mtr_calltracks(x, mtrack_stop, s, ac, av);
}

static void mtr_definelengthandstop(t_mtr *x, t_symbol *s, int ac, t_atom *av){
    mtr_calltracks(x, mtrack_definelengthandstop, s, ac, av);
    mtr_updatemaxdur(x);
}

static void mtr_next(t_mtr *x, t_symbol *s, int ac, t_atom *av){
    mtr_calltracks(x, mtrack_next, s, ac, av);
}

static void mtr_rewind(t_mtr *x, t_symbol *s, int ac, t_atom *av){
    mtr_calltracks(x, mtrack_rewind, s, ac, av);
}

static void mtr_mute(t_mtr *x, t_symbol *s, int ac, t_atom *av){
    mtr_calltracks(x, mtrack_mute, s, ac, av);
}

static void mtr_unmute(t_mtr *x, t_symbol *s, int ac, t_atom *av){
    mtr_calltracks(x, mtrack_unmute, s, ac, av);
}

static void mtr_clear(t_mtr *x, t_symbol *s, int ac, t_atom *av){
    mtr_calltracks(x, mtrack_clear, s, ac, av);
    mtr_updatemaxdur(x);
}

static void mtr_trackspeed(t_mtr *x, t_floatarg f){
    int ntracks = x->x_ntracks;
    t_mtrack **tpp = x->x_tracks;
    while(ntracks--)
        mtrack_trackspeed(*tpp++, f);
}

static void mtr_loop(t_mtr *x, t_floatarg f){
    int ntracks = x->x_ntracks;
    t_mtrack **tpp = x->x_tracks;
    while(ntracks--)
        mtrack_loop(*tpp++, (int)(f != 0));
}

static void mtr_selection(t_mtr *x, t_floatarg f1, t_floatarg f2){
    int ntracks = x->x_ntracks;
    t_mtrack **tpp = x->x_tracks;
    while(ntracks--)
        mtrack_selection(*tpp++, f1, f2);
}

static void mtr_playat(t_mtr *x, t_floatarg f){
    int ntracks = x->x_ntracks;
    t_mtrack **tpp = x->x_tracks;
    while(ntracks--)
        mtrack_playat(*tpp++, f);
}

static void mtr_playatms(t_mtr *x, t_floatarg f){
    int ntracks = x->x_ntracks;
    t_mtrack **tpp = x->x_tracks;
    while(ntracks--)
        mtrack_playatms(*tpp++, f);
}

static void mtr_length(t_mtr *x, t_floatarg f){
    int ntracks = x->x_ntracks;
    t_mtrack **tpp = x->x_tracks;
    while(ntracks--)
        mtrack_length(*tpp++, f);
    mtr_updatemaxdur(x);
}

static void mtr_delay(t_mtr *x, t_floatarg f){
    int ntracks = x->x_ntracks;
    t_mtrack **tpp = x->x_tracks;
    while(ntracks--)
        mtrack_delay(*tpp++, f);
}

static void mtr_first(t_mtr *x, t_floatarg f)
{
    int ntracks = x->x_ntracks;
    t_mtrack **tpp = x->x_tracks;
    float delta = SHARED_FLT_MAX;
    if (f < 0.)
    f = 0.;
    while (ntracks--)
    {
    t_atom *ap = mtrack_getdelay(*tpp);
    if (ap)
    {
        if (delta > ap->a_w.w_float)
        delta = ap->a_w.w_float;
        (*tpp)->tr_listed = 1;
    }
    else (*tpp)->tr_listed = 0;
    tpp++;
    }
    ntracks = x->x_ntracks;
    tpp = x->x_tracks;
    delta -= f;
    while (ntracks--)
    {
    if ((*tpp)->tr_listed)
    {
        t_atom *ap = mtrack_getdelay(*tpp);
        if (ap)
        ap->a_w.w_float -= delta;
    }
    tpp++;
    }
}

static void mtr_doread(t_mtr *x, t_mtrack *target, t_symbol *fname){
    char path[MAXPDSTRING];
    char *bufptr;
    int fd = canvas_open(x->x_cnv, fname->s_name, "", path, &bufptr, MAXPDSTRING, 1);
    if(fd > 0){
        path[strlen(path)]='/';
        sys_close(fd);
    }
    else{
        post("[mtr] file '%s' not found", fname->s_name);
        return;
    }
    FILE *fp;
    // CHECKED no global message
    if((fp = sys_fopen(path, "r"))){
        t_mtrack *tp = 0;
        char linebuf[MTR_FILEBUFSIZE];
        t_binbuf *bb = binbuf_new();
        while (fgets(linebuf, MTR_FILEBUFSIZE, fp))
    {
        char *line = linebuf;
        int linelen;
        while (*line && (*line == ' ' || *line == '\t')) line++;
        if((linelen = strlen(line)))
        {
        if (tp)
        {
            if (!strncmp(line, "end;", 4))
            {
//            post("ok");
            tp = 0;
            }
            else
            {
            int ac;
            binbuf_text(bb, line, linelen);
            if ((ac = binbuf_getnatom(bb))){
                t_atom *ap = binbuf_getvec(bb);
                if (!binbuf_getnatom(tp->tr_binbuf))
                {
                if (ap->a_type != A_FLOAT)
                {
                    t_atom at;
                    SETFLOAT(&at, 0.);
                    binbuf_add(tp->tr_binbuf, 1, &at);
                }
                else if (ap->a_w.w_float < 0.)
                    ap->a_w.w_float = 0.;
                }
                binbuf_add(tp->tr_binbuf, ac, ap);
            }
            }
        }
        else if (!strncmp(line, "track ", 6)){
            int id = strtol(line + 6, 0, 10);
            startpost("[mtr]: Track %d ", id);
            if(id < 1 || id > x->x_ntracks)
                post("no such track");  /* LATER rethink */
            else if (target){
                if(id == target->tr_id)
                    tp = target;
                post("skipped");  /* LATER rethink */
                }
                else
                    tp = x->x_tracks[id - 1];
                if(tp){
                    binbuf_clear(tp->tr_binbuf);
                }
                endpost();
            }
        }
    }
    fclose(fp);
    binbuf_free(bb);
    mtr_updatemaxdur(x);
    }
    else{
        /* CHECKED no complaint, open dialog not presented... */
        /* LATER rethink */
        panel_open(target ? target->tr_filehandle : x->x_filehandle, 0);
    }
}

static int mtr_writetrack(t_mtr *x, t_mtrack *tp, FILE *fp){
    x = NULL;
    int natoms = binbuf_getnatom(tp->tr_binbuf);
    if(natoms){  /* CHECKED empty tracks not stored */
        char sbuf[MTR_FILEBUFSIZE], *bp = sbuf, *ep = sbuf + MTR_FILEBUFSIZE;
        int ncolumn = 0;
        int blockstart = 1;          /* next atom is a delta (first atom of a block) */
        double realtime = 0.;        /* exact running time (ms) */
        double writtentime = 0.;     /* running time as written to file (integer ms) */
        t_atom *ap = binbuf_getvec(tp->tr_binbuf);
        fprintf(fp, "track %d;\n", tp->tr_id);
        for(; natoms--; ap++){
            int length;
            t_atom tmp;
            /* from binbuf_write():
           ``estimate how many characters will be needed.  Printing out
           symbols may need extra characters for inserting backslashes.'' */
            if(ap->a_type == A_SYMBOL || ap->a_type == A_DOLLSYM)
                length = 80 + strlen(ap->a_w.w_symbol->s_name);
            else
                length = 40;
            if(bp > sbuf && ep - bp < length){
                if(fwrite(sbuf, bp - sbuf, 1, fp) < 1)
                    return(1);
                bp = sbuf;
            }
            if(ap->a_type == A_SEMI){
                *bp++ = ';';
                *bp++ = '\n';
                ncolumn = 0;
                blockstart = 1;
            }
            else if(ap->a_type == A_COMMA){
                *bp++ = ',';
                ncolumn++;
            }
            else{
                if(ncolumn){
                    *bp++ = ' ';
                    ncolumn++;
                }
                if(blockstart && ap->a_type == A_FLOAT){
                    /* delta: round so the file only holds integers.  We round the
                       ABSOLUTE time and write the difference to the previously
                       written time, so rounding errors never accumulate. */
                    double delta = ap->a_w.w_float;
                    if(delta < 0.)
                        delta = 0.;
                    realtime += delta;
                    double target = (double)(long)(realtime + 0.5);  /* round to nearest */
                    SETFLOAT(&tmp, (t_float)(target - writtentime));
                    writtentime = target;
                    atom_string(&tmp, bp, (ep - bp) - 2);
                }
                else
                    atom_string(ap, bp, (ep - bp) - 2);
                blockstart = 0;
                length = strlen(bp);
                if(ncolumn && ncolumn + length > MTR_FILEMAXCOLUMNS){
                    bp[-1] = '\n';
                    ncolumn = length;
                }
                else
                    ncolumn += length;
                bp += length;
            }
        }
        if(bp > sbuf && fwrite(sbuf, bp - sbuf, 1, fp) < 1)
            return(1);
        fputs("end;\n", fp);
//        post("Track %d done", tp->tr_id);  /* CHECKED (0-based: not emulated) */
    }
    return(0);
}

// CHECKED empty sequence stored as an empty file
static void mtr_dowrite(t_mtr *x, t_mtrack *source, t_symbol *fname){
    int failed = 0;
    char path[MAXPDSTRING];
    FILE *fp;
    if (x->x_cnv)
    canvas_makefilename(x->x_cnv, fname->s_name, path, MAXPDSTRING);
    else{
        strncpy(path, fname->s_name, MAXPDSTRING);
        path[MAXPDSTRING-1] = 0;
    }
    // CHECKED no global message
    if((fp = sys_fopen(path, "w"))){ // CHECKED single-track writing does not seem to work (a bug?)
        if(source)
            failed = mtr_writetrack(x, source, fp);
        else{
            int id;
            t_mtrack **tpp;
            for(id = 0, tpp = x->x_tracks; id < x->x_ntracks; id++, tpp++)
                if((failed = mtr_writetrack(x, *tpp, fp)))
                    break;
        }
//    if (failed) sys_unixerror(path);  // LATER rethink
        fclose(fp);
    }
    else{
//    sys_unixerror(path);  // LATER rethink
        failed = 1;
    }
    if(failed)
        pd_error(x, "[mtr]: writing text file \"%s\" failed", path);
}

static void mtr_readhook(t_pd *z, t_symbol *fname, int ac, t_atom *av){
    av = NULL;
    ac = 0;
    mtr_doread((t_mtr *)z, 0, fname);
}

static void mtr_writehook(t_pd *z, t_symbol *fname, int ac, t_atom *av){
    av = NULL;
    ac = 0;
    mtr_dowrite((t_mtr *)z, 0, fname);
}

static void mtr_embedhook(t_pd *z, t_binbuf *bb, t_symbol *bindsym){
    t_mtr *x = (t_mtr *)z;
    if(x->x_embed){
        int ntracks = x->x_ntracks;
           t_mtrack **tpp = x->x_tracks;
        binbuf_addv(bb, "ssi;", bindsym, gensym("embed"), 1);
        while(ntracks--){
            t_mtrack *tp = *tpp++;
            binbuf_addv(bb, "ssi", bindsym, gensym("_track"), tp->tr_id);
            binbuf_addbinbuf(bb, tp->tr_binbuf);
            binbuf_addsemi(bb);
        }
    }
    obj_saveformat((t_object *)x, bb);
}

static void mtr_embtrack(t_mtr *x, t_symbol *s, int ac, t_atom *av){
    int id;
    t_mtrack *tp;
    if(ac && av->a_type == A_FLOAT){
        id = (int)av->a_w.w_float;
        ac--, av++;
    }
    tp = x->x_tracks[id - 1];
    if(tp && tp->tr_id == id){
        binbuf_clear(tp->tr_binbuf);
        binbuf_restore(tp->tr_binbuf, ac, av);
        mtr_updatemaxdur(x);
    }
    
}

static void mtr_read(t_mtr *x, t_symbol *s){
    if(s && s != &s_)
        mtr_doread(x, 0, s);
    else
        panel_open(x->x_filehandle, 0);
}

static void mtr_write(t_mtr *x, t_symbol *s){
    if(s && s != &s_)
        mtr_dowrite(x, 0, s);
    else
        panel_save(x->x_filehandle, canvas_getdir(x->x_cnv), 0);
}

static void mtr_free(t_mtr *x){
    file_free(x->x_filehandle);
    if(x->x_tracks){
        int ntracks = x->x_ntracks;
        t_mtrack **tpp = x->x_tracks;
        while(ntracks--){
            t_mtrack *tp = *tpp++;
            file_free(tp->tr_filehandle);
            if(tp->tr_binbuf)
                binbuf_free(tp->tr_binbuf);
            if(tp->tr_clock)
                clock_free(tp->tr_clock);
            pd_free((t_pd *)tp);
        }
        freebytes(x->x_tracks, x->x_ntracks * sizeof(*x->x_tracks));
    }
}

static void *mtr_new(t_symbol *s, int ac, t_atom *av){
    s = NULL;
    t_mtr *x = 0;
    int ntracks = 1;
    if(ac && av->a_type == A_FLOAT){ // ntracks
        ntracks = (int)av->a_w.w_float;
        ac--, av++;
    }
    t_mtrack **tracks;
    if(ntracks < 1)
        ntracks = 1;
    if((tracks = getbytes(ntracks * sizeof(*tracks)))){
        int i;
        t_mtrack **tpp;
        for(i = 0, tpp = tracks; i < ntracks; i++, tpp++){
            if(!(*tpp = (t_mtrack *)pd_new(mtrack_class)) ||
            !((*tpp)->tr_binbuf = binbuf_new()) ||
            !((*tpp)->tr_clock = clock_new(*tpp, (t_method)mtrack_tick))){
                if(*tpp)
                    pd_free((t_pd *)*tpp);
                if((*tpp)->tr_binbuf)
                    binbuf_free((*tpp)->tr_binbuf);
                while(i--){
                    tpp--;
                    binbuf_free((*tpp)->tr_binbuf);
                    clock_free((*tpp)->tr_clock);
                    pd_free((t_pd *)*tpp);
                }
            return(0);
            }
        }
        if((x = (t_mtr *)pd_new(mtr_class))){
            int id;
            t_outlet *mainout = outlet_new((t_object *)x, &s_list);
            x->x_cnv = canvas_getcurrent();
            x->x_filehandle = file_new((t_pd *)x, mtr_embedhook, mtr_readhook, mtr_writehook, 0);
            if(ntracks > MTR_C74MAXTRACKS)
                ntracks = MTR_C74MAXTRACKS;
            x->x_ntracks = ntracks;
            x->x_tracks = tracks;
            x->x_speed = 1;
            x->x_embed = 0;
            x->x_maxdur = 0.;
            for(id = 1; id <= ntracks; id++, tracks++){  // CHECKED 1-based
                t_mtrack *tp = *tracks;
                inlet_new((t_object *)x, (t_pd *)tp, 0, 0);
                tp->tr_trackout = outlet_new((t_object *)x, &s_);
                tp->tr_mainout = mainout;
                tp->tr_owner = x;
                tp->tr_id = id;
                tp->tr_listed = 0;
                tp->tr_filehandle = file_new((t_pd *)tp, 0, mtrack_readhook, mtrack_writehook, 0);
                tp->tr_mode = MTR_STEPMODE;
                tp->tr_muted = 0;
                tp->tr_loop = 0;
                tp->tr_sel_start = 0.;
                tp->tr_sel_end = 1.;
                tp->tr_playat = -1.;
                tp->tr_runstart = 0.;
                tp->tr_length = 0.;
                tp->tr_restarted = 0;
                tp->tr_atdelta = 0;
                tp->tr_ixnext = 0;
                tp->tr_tempo = 1.;
                tp->tr_prevtime = 0.;
                tp->tr_basepos = 0.;
                tp->tr_basetime = 0.;
                tp->tr_target = 0.;
                tp->tr_duetime = 0.;
                tp->tr_armed = 0;
            }
            mtr_updatemaxdur(x);
        }
    }
    while(ac){
        if((av)->a_type == A_SYMBOL){
            t_symbol *sym = atom_getsymbol(av);
            ac--, av++;
            if(sym == gensym("@trackspeed")){
                if(ac && (av)->a_type == A_FLOAT){
                    mtr_trackspeed(x, atom_getfloat(av));
                    ac--, av++;
                }
            }
            else if(sym == gensym("@speed")){
                if(ac && (av)->a_type == A_FLOAT){
                    mtr_speed(x, atom_getfloat(av));
                    ac--, av++;
                }
            }
            else if(sym == gensym("@selection")){
                if(ac > 1 && (av)->a_type == A_FLOAT && (av+1)->a_type == A_FLOAT){
                    mtr_selection(x, atom_getfloat(av), atom_getfloat(av+1));
                    ac--, av++;
                    ac--, av++;
                }
            }
            else if(sym == gensym("@length")){
                if(ac && (av)->a_type == A_FLOAT){
                    mtr_length(x, atom_getfloat(av));
                    ac--, av++;
                }
            }
            else if(sym == gensym("@embed")){
                if(ac && (av)->a_type == A_FLOAT){
                    x->x_embed = (int)(atom_getfloat(av) != 0);
                    ac--, av++;
                }
            }
            else if(sym == gensym("@loop")){
                if(ac && (av)->a_type == A_FLOAT){
                    mtr_loop(x, atom_getfloat(av));
                    ac--, av++;
                }
            }

        }
        else
            ac--, av++;
    }
    return(x);
}

CYCLONE_OBJ_API void mtr_setup(void){
    mtrack_class = class_new(gensym("_mtrack"), 0, 0,
        sizeof(t_mtrack), CLASS_PD | CLASS_NOINLET, 0);
    class_addbang(mtrack_class, mtrack_bang);
    class_addfloat(mtrack_class, mtrack_float);
    class_addsymbol(mtrack_class, mtrack_symbol);
    class_addanything(mtrack_class, mtrack_anything);
    class_addlist(mtrack_class, mtrack_list);
    class_addmethod(mtrack_class, (t_method)mtrack_record, gensym("record"), 0);
    class_addmethod(mtrack_class, (t_method)mtrack_stop, gensym("stop"), 0);
    class_addmethod(mtrack_class, (t_method)mtrack_definelengthandstop, gensym("definelengthandstop"), 0);
    class_addmethod(mtrack_class, (t_method)mtrack_next, gensym("next"), 0);
    class_addmethod(mtrack_class, (t_method)mtrack_rewind, gensym("rewind"), 0);
    class_addmethod(mtrack_class, (t_method)mtrack_mute, gensym("mute"), 0);
    class_addmethod(mtrack_class, (t_method)mtrack_unmute, gensym("unmute"), 0);
    class_addmethod(mtrack_class, (t_method)mtrack_clear, gensym("clear"), 0);
    class_addmethod(mtrack_class, (t_method)mtrack_delay, gensym("delay"), A_FLOAT, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_first, gensym("first"), A_FLOAT, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_read, gensym("read"), A_DEFSYM, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_write, gensym("write"), A_DEFSYM, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_trackspeed, gensym("trackspeed"), A_FLOAT, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_loop, gensym("loop"), A_FLOAT, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_play, gensym("play"), 0);
    class_addmethod(mtrack_class, (t_method)mtrack_playat, gensym("playat"), A_FLOAT, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_playatms, gensym("playatms"), A_FLOAT, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_length, gensym("length"), A_FLOAT, 0);
    /*    class_addmethod(mtrack_class, (t_method)mtrack_selection, gensym("selection"), A_FLOAT, A_FLOAT, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_deleteeventat, gensym("deleteeventat"), A_GIMME, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_cleareventat, gensym("cleareventat"), A_GIMME, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_addevent, gensym("addevent"), A_GIMME, 0);
    class_addmethod(mtrack_class, (t_method)mtrack_dump, gensym("debug"), 0);*/
    mtr_class = class_new(gensym("mtr"), (t_newmethod)mtr_new,
        (t_method)mtr_free, sizeof(t_mtr), 0, A_GIMME, 0);
    //    class_addmethod(mtr_class, (t_method)mtr_selection, gensym("selection"), A_FLOAT, A_FLOAT, 0);
    class_addmethod(mtr_class, (t_method)mtr_speed, gensym("speed"), A_FLOAT, 0);
    class_addmethod(mtr_class, (t_method)mtr_trackspeed, gensym("trackspeed"), A_FLOAT, 0);
    class_addmethod(mtr_class, (t_method)mtr_embed, gensym("embed"), A_FLOAT, 0);
    class_addmethod(mtr_class, (t_method)mtr_loop, gensym("loop"), A_FLOAT, 0);
    class_addmethod(mtr_class, (t_method)mtr_record, gensym("record"), A_GIMME, 0);
    class_addmethod(mtr_class, (t_method)mtr_stop, gensym("stop"), A_GIMME, 0);
    class_addmethod(mtr_class, (t_method)mtr_definelengthandstop, gensym("definelengthandstop"), A_GIMME, 0);
    class_addmethod(mtr_class, (t_method)mtr_next, gensym("next"), A_GIMME, 0);
    class_addmethod(mtr_class, (t_method)mtr_rewind, gensym("rewind"), A_GIMME, 0);
    class_addmethod(mtr_class, (t_method)mtr_mute, gensym("mute"), A_GIMME, 0);
    class_addmethod(mtr_class, (t_method)mtr_unmute, gensym("unmute"), A_GIMME, 0);
    class_addmethod(mtr_class, (t_method)mtr_clear, gensym("clear"), A_GIMME, 0);
    class_addmethod(mtr_class, (t_method)mtr_delay, gensym("delay"), A_FLOAT, 0);
    class_addmethod(mtr_class, (t_method)mtr_first, gensym("first"), A_FLOAT, 0);
    class_addmethod(mtr_class, (t_method)mtr_read, gensym("read"), A_DEFSYM, 0);
    class_addmethod(mtr_class, (t_method)mtr_write, gensym("write"), A_DEFSYM, 0);
    class_addmethod(mtr_class, (t_method)mtr_play, gensym("play"), A_GIMME, 0);
    class_addmethod(mtr_class, (t_method)mtr_playat, gensym("playat"), A_FLOAT, 0);
    class_addmethod(mtr_class, (t_method)mtr_playatms, gensym("playatms"), A_FLOAT, 0);
    class_addmethod(mtr_class, (t_method)mtr_length, gensym("length"), A_FLOAT, 0);
    class_addmethod(mtr_class, (t_method)mtr_embtrack, gensym("_track"), A_GIMME, 0);
    file_setup(mtr_class, 1);
}
