// The offline game's bots (net_bots.hpp). They play with the buttons a person has (turn, walk or drive, shoot, get
// in and out of cars, jump), from what they see of the city: where the other players are, where they are going
// and whether they are moving.
#include "net_bots.hpp"
#include "Game.hpp"
#include "NetPlay.hpp"
#include "Ped.hpp"
#include "Player.hpp"
#include "Char_Pool.hpp"
#include "enums.hpp"
#include "input_bits.hpp"
#include "network_data.hpp"
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <vector>

namespace PortBots
{
namespace
{
std::vector<u32> sIds;
int sSkill = 1;

struct Brain
{
    int mLeftSign = 0;   // whether Left raises the angle (+1) or lowers it (-1); learnt by trying
    int mCalibTicks = 0;
    int mCalibStart = 0;
    float mLastX = 0, mLastY = 0;
    int mStillTicks = 0;
    int mEvadeTicks = 0;
    int mEvadeTurn = 0;
    int mCarTicks = 0;   // since getting in or out
    int mEnterCooldown = 0;
    int mTarget = -1;
    int mRetargetTicks = 0;
    int mAimTicks = 0;
    u32 mRng = 0;
    u32 mTick = 0;
    bool mWasDead = false;
    u32 mLastIn = 0;
    int mDetourTicks = 0; // going round something: heading mDetourAngle
    int mDetourAngle = 0;
    int mBlocks = 0;      // times blocked lately, for longer detours
    bool mJumpNow = false;
    float mBestDist = 1e9f; // the nearest it got to the target lately
    int mNoProgress = 0;
    int mLastTargetHealth = -1; // fists: whether they are landing
    int mNoHitTicks = 0;
    int mBackOff = 0;
    int mLastMoved = 0;
};
Brain sBrains[MAX_PLAYERS];

u32 Rand(Brain& b)
{
    b.mRng = b.mRng * 1103515245u + 12345u;
    return b.mRng >> 16;
}

float F(Fix16 v)
{
    return v.mValue / 16384.0f;
}

// The game's angles: 1440 a turn, 0 along +y and a quarter turn along +x (Fix16::atan2_fixed).
int AngleTo(float dx, float dy)
{
    int a = (int)lroundf(atan2f(dx, dy) * (720.0f / 3.14159265f));
    return (a % 1440 + 1440) % 1440;
}

int Diff(int want, int have)
{
    int d = (want - have) % 1440;
    if (d >= 720)
        d -= 1440;
    if (d < -720)
        d += 1440;
    return d;
}

// A player's ped, alive: none while wasted or busted, as the dead ped is freed while the player waits to come back
// (its pointer left behind, and what it points to reused).
Ped* PedOf(int slot)
{
    Player* p = gGame_0x40 && slot >= 0 && slot < MAX_PLAYERS ? gGame_0x40->GetPlayer((u8)slot) : NULL;
    if (!p || !p->GetInUse() || p->mWastedOrBusted)
    {
        return NULL;
    }
    Ped* ped = p->GetPlayerPed();
    if (!ped || !gPedManager || gPedManager->PedById(ped->mId) != ped)
    {
        return NULL;
    }
    return ped->GetPedState() != ped_state_1::dead_9 && ped->get_health() > 0 && (ped->mGameObject || ped->get_car()) ? ped : NULL;
}

u32 Think(int slot)
{
    Brain& b = sBrains[slot];
    b.mTick++;
    if (!b.mRng)
    {
        b.mRng = 0x9E3779B9u * (slot + 1);
    }
    Ped* me = PedOf(slot);
    if (!me)
    {
        // Dead: the game brings the player back; a press now and then, as a person waiting would.
        b.mWasDead = true;
        b.mStillTicks = 0;
        return (b.mTick % 30) == 0 ? input_bit::Attack : 0;
    }
    if (b.mWasDead)
    {
        b.mWasDead = false;
        b.mTarget = -1;
        b.mCarTicks = 0;
    }
    const float x = F(me->get_cam_x()), y = F(me->get_cam_y()), z = F(me->get_cam_z());
    const int rot = me->GetRotation().rValue;
    const bool inCar = me->get_car() != NULL;

    // Which way Left turns: held for a few ticks at the start, and the angle watched.
    if (!b.mLeftSign)
    {
        if (b.mCalibTicks == 0)
        {
            b.mCalibStart = rot;
        }
        if (++b.mCalibTicks < 8)
        {
            return input_bit::Left;
        }
        const int d = Diff(rot, b.mCalibStart);
        b.mLeftSign = d > 0 ? 1 : d < 0 ? -1 : 0;
        b.mCalibTicks = 0;
        if (!b.mLeftSign && b.mTick > 120)
        {
            b.mLeftSign = 1; // never saw it turn: guess
        }
        return 0;
    }

    // The target: the nearest other player alive, looked for again every couple of seconds.
    if (--b.mRetargetTicks <= 0 || !PedOf(b.mTarget))
    {
        b.mRetargetTicks = 60;
        float best = 1e9f;
        b.mTarget = -1;
        for (int i = 0; i < MAX_PLAYERS; i++)
        {
            Ped* p = i != slot ? PedOf(i) : NULL;
            if (p)
            {
                const float dx = F(p->get_cam_x()) - x, dy = F(p->get_cam_y()) - y;
                const float d = dx * dx + dy * dy + (fabsf(F(p->get_cam_z()) - z) > 1.5f ? 100.0f : 0.0f);
                if (d < best)
                {
                    best = d;
                    b.mTarget = i;
                }
            }
        }
    }

    u32 in = 0;
    // Stuck: pressing on and not getting anywhere (walking into a wall jitters on the spot), judged over a second.
    if (b.mTick % 30 == 0)
    {
        const float moved = fabsf(x - b.mLastX) + fabsf(y - b.mLastY);
        b.mStillTicks = moved < (inCar ? 1.0f : 0.6f) ? b.mStillTicks + 30 : 0;
        b.mLastX = x;
        b.mLastY = y;
    }
    if (b.mEvadeTicks > 0)
    {
        b.mEvadeTicks--;
        in |= b.mEvadeTurn > 0 ? input_bit::Left : input_bit::Right;
        if (b.mEvadeTicks < 25)
        {
            in |= inCar ? input_bit::Backward : input_bit::Forward;
        }
        if (!inCar && b.mEvadeTicks == 10)
        {
            in |= input_bit::HandbrakeJump;
        }
        return in;
    }
    if (b.mStillTicks > (inCar ? 45 : 30))
    {
        b.mStillTicks = 0;
        // Round it: off to one side for a while, longer each time it happens again soon.
        b.mBlocks = b.mBlocks < 6 ? b.mBlocks + 1 : 6;
        b.mDetourAngle = (rot + ((Rand(b) & 1) ? 360 : -360) + (int)(Rand(b) % 180) - 90 + 1440) % 1440;
        b.mDetourTicks = 45 * b.mBlocks + (int)(Rand(b) % 45);
        b.mEvadeTicks = inCar ? 20 : 0; // a car backs off first
        b.mEvadeTurn = (Rand(b) & 1) ? 1 : -1;
        // Long stuck in a car: get out.
        if (inCar && b.mCarTicks > 90)
        {
            b.mEvadeTicks = 0;
            b.mCarTicks = 0;
            return input_bit::EnterExit;
        }
    }
    if (b.mCarTicks < 100000)
    {
        b.mCarTicks++;
    }
    if (b.mEnterCooldown > 0)
    {
        b.mEnterCooldown--;
    }

    Ped* target = PedOf(b.mTarget);
    float tx, ty;
    if (target)
    {
        tx = F(target->get_cam_x());
        ty = F(target->get_cam_y());
    }
    else
    {
        // Nobody to chase: wander.
        tx = x + 10.0f * sinf((b.mTick / 90 + slot) * 1.7f);
        ty = y + 10.0f * cosf((b.mTick / 90 + slot) * 2.3f);
    }
    const float dx = tx - x, dy = ty - y;
    const float dist = sqrtf(dx * dx + dy * dy);
    int want = AngleTo(dx, dy);
    if (b.mDetourTicks > 0)
    {
        b.mDetourTicks--;
        if (target && dist < 4.0f)
        {
            b.mDetourTicks = 0; // close enough to fight
        }
        else
        {
            want = b.mDetourAngle;
            // Low walls and fences: jumped now and then while going round.
            if (!inCar && b.mDetourTicks % 40 == 20)
            {
                b.mJumpNow = true;
            }
        }
    }
    else if (b.mTick % 300 == 0 && b.mBlocks > 0)
    {
        b.mBlocks--;
    }
    // Sliding along a wall gets nowhere though it moves: no nearer the target in three seconds is stuck too.
    if (target && b.mDetourTicks == 0 && dist > 6.0f)
    {
        if (dist < b.mBestDist - 1.0f)
        {
            b.mBestDist = dist;
            b.mNoProgress = 0;
        }
        else if (++b.mNoProgress > 90)
        {
            b.mNoProgress = 0;
            b.mBestDist = 1e9f;
            b.mBlocks = b.mBlocks < 6 ? b.mBlocks + 1 : 6;
            b.mDetourAngle = (want + ((Rand(b) & 1) ? 360 : -360) + 1440) % 1440;
            b.mDetourTicks = 45 * b.mBlocks + (int)(Rand(b) % 45);
            want = b.mDetourAngle;
        }
    }
    else
    {
        b.mBestDist = 1e9f;
        b.mNoProgress = 0;
    }
    int d = Diff(want, rot);
    // Easy bots aim worse.
    const int slack = sSkill == 0 ? 110 : sSkill == 1 ? 80 : 60;
    // A tick turns up to 48 once turning has built up: inside this it would swing past and back. Close in, the turn is
    // started from still, which is slow at first, so the aim can be finer (a punch lands only straight ahead).
    const int deadZone = inCar ? 40 : (target && dist < 2.5f && b.mDetourTicks == 0) ? 8 : 30;
    if (d > deadZone)
    {
        in |= b.mLeftSign > 0 ? input_bit::Left : input_bit::Right;
    }
    else if (d < -deadZone)
    {
        in |= b.mLeftSign > 0 ? input_bit::Right : input_bit::Left;
    }
    const int aimD = Diff(AngleTo(dx, dy), rot);
    const bool facing = aimD < slack && aimD > -slack && b.mDetourTicks == 0;
    static const bool sLog = getenv("GTA2_BOT_LOG") != NULL;
    if (sLog && b.mTick % 97 == 0)
    {
        fprintf(stderr, "bot %d: at %.1f,%.1f rot %d %s, target %d at %.1f, turn %d, detour %d, health %d, target health %d, in %x\n", slot, x, y, rot,
                inCar ? "driving" : "on foot", b.mTarget, dist, d, b.mDetourTicks, (int)me->get_health(), target ? (int)target->get_health() : -1, b.mLastIn);
    }

    if (inCar)
    {
        // Drive at them (running them over counts), slowing for sharp turns; out when close or when the car
        // has been a while.
        if (abs(d) < 400 || dist > 6.0f)
        {
            in |= input_bit::Forward;
        }
        else
        {
            in |= input_bit::Backward;
        }
        if (abs(d) > 300 && dist > 4.0f)
        {
            in |= input_bit::HandbrakeJump;
        }
        if (target && dist < 3.0f && b.mCarTicks > 60 && b.mEnterCooldown == 0)
        {
            b.mCarTicks = 0;
            b.mEnterCooldown = 90;
            in |= input_bit::EnterExit;
        }
        if (target && facing && dist < 10.0f && (b.mTick & 3) < 2)
        {
            in |= input_bit::Attack; // the car's gun, if it has one
        }
    }
    else
    {
        // Fists need to be up close; a gun can stand off.
        const bool armed = me->mSelectedWeapon != NULL;
        // Fists stop hurting at 30 health (GTA2's rule, Ped::HandleClosePedInteraction): then a car, to run them down.
        if (!armed && target && target->get_health() <= 30 && b.mEnterCooldown == 0)
        {
            b.mEnterCooldown = 120;
            b.mCarTicks = 0;
            if (dist < 2.0f)
            {
                b.mDetourAngle = (AngleTo(dx, dy) + 720) % 1440; // away from them, to find one
                b.mDetourTicks = 60;
            }
            return in | input_bit::EnterExit;
        }
        // Punching and nothing landing (too close, or the wrong side): a step back and in again.
        if (b.mBackOff > 0)
        {
            b.mBackOff--;
            return in | input_bit::Backward;
        }
        if (target && !armed && dist < 1.0f)
        {
            const int th = target->get_health();
            b.mNoHitTicks = th < b.mLastTargetHealth ? 0 : b.mNoHitTicks + 1;
            b.mLastTargetHealth = th;
            if (b.mNoHitTicks > 45)
            {
                b.mNoHitTicks = 0;
                b.mBackOff = 8 + (int)(Rand(b) % 8);
            }
        }
        else
        {
            b.mNoHitTicks = 0;
            b.mLastTargetHealth = target ? target->get_health() : -1;
        }
        if (!target || dist > (armed ? 2.5f : 0.3f) || !facing)
        {
            if (abs(d) < 360)
            {
                in |= input_bit::Forward;
            }
        }
        // Shoot when lined up and near enough; hard bots fire sooner.
        const float range = !armed ? 1.2f : sSkill == 2 ? 9.0f : sSkill == 1 ? 7.0f : 5.0f;
        if (target && facing && dist < range)
        {
            // Pressed again and again: a punch, and a pistol shot, come with each press.
            // Fists are held (the punch lands partway through its animation); a gun is pressed again and again, as a
            // pistol fires once a press.
            if (++b.mAimTicks > (sSkill == 0 ? 12 : sSkill == 1 ? 6 : 2) && (!armed || (b.mTick & 3) < 2))
            {
                in |= input_bit::Attack;
            }
        }
        else
        {
            b.mAimTicks = 0;
        }
        // Far away: take a car (the game walks the player to the nearest one).
        if (dist > 14.0f && b.mEnterCooldown == 0 && b.mCarTicks > 150 && (Rand(b) % 60) == 0)
        {
            b.mCarTicks = 0;
            b.mEnterCooldown = 150;
            in |= input_bit::EnterExit;
        }
        if (b.mJumpNow)
        {
            b.mJumpNow = false;
            in |= input_bit::HandbrakeJump | input_bit::Forward;
        }
        // Boxed in for a while: a car may get out where feet can't.
        if (b.mBlocks >= 4 && b.mEnterCooldown == 0)
        {
            b.mEnterCooldown = 200;
            b.mCarTicks = 0;
            in |= input_bit::EnterExit;
        }
        // Now and then the next weapon, to use what was picked up.
        if ((b.mTick % 600) == (u32)slot * 50)
        {
            in |= input_bit::NextWeapon;
        }
    }
    return in;
}
} // namespace

void Add(u32 dpid)
{
    sIds.push_back(dpid);
}

void Remove(u32 dpid)
{
    for (size_t i = 0; i < sIds.size(); i++)
    {
        if (sIds[i] == dpid)
        {
            sIds.erase(sIds.begin() + i);
            return;
        }
    }
}

void Clear()
{
    sIds.clear();
    memset(sBrains, 0, sizeof(sBrains));
    for (Brain& b : sBrains)
    {
        b = Brain();
    }
}

int Count()
{
    return (int)sIds.size();
}

u32 Id(int i)
{
    return i >= 0 && i < (int)sIds.size() ? sIds[i] : 0;
}

u32 SlotMask()
{
    u32 mask = 0;
    for (int i = 0; i < MAX_PLAYERS; i++)
    {
        const Network_Player& p = gNetPlay.mN2.mPlayers[i];
        if (!p.mInUse)
        {
            continue;
        }
        for (u32 id : sIds)
        {
            if ((u32)p.mPlayerId == id)
            {
                mask |= 1u << i;
            }
        }
    }
    return mask;
}

u32 FillInputs(Network_PlayerInputs* pInputs, u32 localSlot)
{
    const u32 mask = sIds.empty() ? 0 : SlotMask();
    // GTA2_TEST_KILL=tick: a tick into the game, the first bot dies as if the local player had shot it (tests).
    static const int sKillAt = getenv("GTA2_TEST_KILL") ? atoi(getenv("GTA2_TEST_KILL")) : -1;
    static int sTicks;
    if (sKillAt >= 0 && ++sTicks == sKillAt)
    {
        // GTA2_TEST_KILL_ME=1: the other way round, the local player killed by the first bot.
        const bool meDies = getenv("GTA2_TEST_KILL_ME") != NULL;
        Ped* me = PedOf((int)localSlot);
        for (int i = 0; i < MAX_PLAYERS && me; i++)
        {
            Ped* bot = (mask & (1u << i)) ? PedOf(i) : NULL;
            if (bot)
            {
                Ped* victim = meDies ? me : bot;
                fprintf(stderr, "test: %s killed\n", meDies ? "the local player" : "a bot");
                victim->mKillerId = meDies ? bot->mId : me->mId;
                victim->mDeathCause = 1;
                victim->mKillerIdTimer = 50;
                victim->TakeDamage(200);
                break;
            }
        }
    }
    for (int i = 0; i < MAX_PLAYERS; i++)
    {
        if (mask & (1u << i))
        {
            pInputs->mInputs[i].mInputs = Think(i);
            sBrains[i].mLastIn = pInputs->mInputs[i].mInputs;
            pInputs->mInputs[i].mRng = pInputs->mInputs[localSlot].mRng;
        }
    }
    return mask;
}

void SetSkill(int skill)
{
    sSkill = skill < 0 ? 0 : skill > 2 ? 2 : skill;
}

int Skill()
{
    return sSkill;
}
} // namespace PortBots
