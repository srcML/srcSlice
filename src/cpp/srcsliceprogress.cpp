// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file srcsliceprogress.cpp
 *
 * @copyright Copyright (C) 2018-2024 srcML, LLC. (www.srcML.org)
 *
 * This file is part of the srcSlice application.
 */

#include "srcsliceprogress.hpp"

#include <cmath>
#include <cstdio>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <unistd.h>

std::string terminalOutput;
std::string coutLineBuffer;
std::string cerrLineBuffer;

// Guards terminalOutput, coutLineBuffer and cerrLineBuffer. These are written
// by whichever thread prints and read/cleared by the display thread.
static std::mutex termMutex;

std::string format_time(double seconds) {
    int minutes = static_cast<int>(seconds / 60);
    double sec_rem = seconds - (minutes * 60);

    std::ostringstream out;
    out << minutes << "m" << std::fixed << std::setprecision(3) << sec_rem << "s";
    return out.str();
}

//#############################################################################
// Shared drawing helpers
//#############################################################################

// universal char codes
static constexpr const char* kBarFilled = "\u2588";  // █ FULL BLOCK
static constexpr const char* kBarEmpty  = "\u2591";  // ░ LIGHT SHADE

static std::string BuildBar(size_t done, size_t total) {
    double rawPercentage = total > 0 ? static_cast<double>(done) / total * 100.0 : 100.0;
    double percentage = std::round(rawPercentage * 10.0) / 10.0;  // 1 decimal place

    const int barSize = 25;
    int barFill = static_cast<int>(barSize * (percentage / 100.0));

    std::string bar = "[";
    for (int j = 0; j < barSize; ++j) {
        bar += (j < barFill) ? kBarEmpty : kBarFilled;
    }

    char pct[32];
    std::snprintf(pct, sizeof(pct), "] %.1f%%", percentage);
    bar += pct;
    return bar;
}

// Draws one complete frame with a single write:
//   1. clear the bar row
//   2. print any queued cout/cerr text (it scrolls up above the bar)
//   3. clear the new bar row, draw the bar with autowrap off so an overlong
//      line truncates instead of wrapping onto a second physical row
//   4. erase anything to the right of the bar and return to column 0
static void DrawFrame(const std::string& barLine) {
    std::string pending;
    {
        std::lock_guard<std::mutex> lk(termMutex);
        pending.swap(terminalOutput);
    }

    std::string frame;
    frame.reserve(pending.size() + barLine.size() + 32);

    frame += "\r\033[2K";
    frame += pending;
    frame += "\033[?7l";    // autowrap off
    frame += "\r\033[2K";
    frame += barLine;
    frame += "\033[K";      // erase to end of line
    frame += "\033[?7h\r";  // autowrap on, back to column 0

    fwrite(frame.data(), 1, frame.size(), stdout);
    fflush(stdout);
}

// Called from Finish(): writes out queued text plus any partial line that never
// got its newline, and leaves the cursor on a clean, cleared row.
static void FlushPending() {
    std::string pending;
    {
        std::lock_guard<std::mutex> lk(termMutex);
        if (!coutLineBuffer.empty()) { terminalOutput += coutLineBuffer + "\n"; coutLineBuffer.clear(); }
        if (!cerrLineBuffer.empty()) { terminalOutput += cerrLineBuffer + "\n"; cerrLineBuffer.clear(); }
        pending.swap(terminalOutput);
    }

    std::string out = "\r\033[2K";
    out += pending;
    out += "\033[?7h\033[2K\r";  // make sure autowrap is back on and the row is clear

    fwrite(out.data(), 1, out.size(), stdout);
    fflush(stdout);
}


//#############################################################################
// Stream redirection
//#############################################################################

// Handlers are defined at the bottom of this file.
void coutHandler(const std::string& s);
void cerrHandler(const std::string& s);

static CallbackBuf& CoutRedirect() { static CallbackBuf b(coutHandler); return b; }
static CallbackBuf& CerrRedirect() { static CallbackBuf b(cerrHandler); return b; }

// Guarantees cout/cerr feed the handlers while a bar's display thread runs.
// Anything that reaches the terminal without going through a handler lands on
// the bar row, overwrites only its first N columns, and leaves the rest of the
// old bar behind. Skipped if the caller already installed a CallbackBuf.
static void InstallRedirect() {
    if (!dynamic_cast<CallbackBuf*>(std::cout.rdbuf())) std::cout.rdbuf(&CoutRedirect());
    if (!dynamic_cast<CallbackBuf*>(std::cerr.rdbuf())) std::cerr.rdbuf(&CerrRedirect());
}

//#############################################################################
//#############################################################################

ProgressBar::ProgressBar(size_t c): count(c), i(0) {
    oldCoutBuf = std::cout.rdbuf();
    oldCerrBuf = std::cerr.rdbuf();
    InstallRedirect();

    actionFinished = false;

    // start the display thread that shows how far the progress of an action
    // is near real-time
    displayThread = std::thread(&ProgressBar::Update, this);
}

ProgressBar::~ProgressBar() {
    // ensure thread clean up occurs on obj dtor
    actionFinished = true;
    if (displayThread.joinable()) displayThread.join();

    std::cout.rdbuf(oldCoutBuf);
    std::cerr.rdbuf(oldCerrBuf);
}

// stdout buffers are set to normal destinations when this executes
void ProgressBar::Finish() {
    if (!actionFinished) {
        actionFinished = true;
        if (displayThread.joinable()) displayThread.join();
    }

    std::cout.rdbuf(oldCoutBuf);
    std::cerr.rdbuf(oldCerrBuf);

    FlushPending();
    std::cout << "[+] Finished!" << std::endl;
};

void ProgressBar::Increment() {
    if (i < count) {
        ++i;
    } else {
        actionFinished = true;
    }
}

// continuously ran and ensures progress bar only displays once
// and is always at the bottom of the screen pushing other stdout
// prints above it
void ProgressBar::Update() {
    while (!actionFinished) {
        usleep(2000);
        Log();
    }
}

// cout and cerr appear above the status bar
void ProgressBar::Log() {
    DrawFrame(BuildBar(i, count));
}

//#############################################################################
//#############################################################################

IdleBar::IdleBar() {
    // track default buffers for out streams
    oldCoutBuf = std::cout.rdbuf();
    oldCerrBuf = std::cerr.rdbuf();
    InstallRedirect();

    actionFinished = false;

    startTime = std::chrono::steady_clock::now();
    // start the display thread that shows how far the progress of an action
    // is near real-time
    displayThread = std::thread(&IdleBar::Update, this);
}

IdleBar::~IdleBar() {
    // ensure thread clean up occurs on obj dtor
    actionFinished = true;
    if (displayThread.joinable()) displayThread.join();

    std::cout.rdbuf(oldCoutBuf);
    std::cerr.rdbuf(oldCerrBuf);
}

void IdleBar::Reset() {
    // assigning to a joinable std::thread calls std::terminate
    actionFinished = true;
    if (displayThread.joinable()) displayThread.join();

    oldCoutBuf = std::cout.rdbuf();
    oldCerrBuf = std::cerr.rdbuf();
    InstallRedirect();

    actionFinished = false;

    startTime = std::chrono::steady_clock::now();
    // start the display thread that shows how far the progress of an action
    // is near real-time
    displayThread = std::thread(&IdleBar::Update, this);
};

// stdout buffers are set to normal destinations when this executes
void IdleBar::Finish(std::string msg) {
    if (!actionFinished) {
        actionFinished = true;
        if (displayThread.joinable()) displayThread.join();
    }

    std::cout.rdbuf(oldCoutBuf);
    std::cerr.rdbuf(oldCerrBuf);

    FlushPending();

    // Show elapsed time
    endTime = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double>(endTime - startTime).count();
    std::cout << "final time elapsed    " << format_time(elapsed) << " " << msg << std::endl;
};

// continuously ran and ensures progress bar only displays once
// and is always at the bottom of the screen pushing other stdout
// prints above it
void IdleBar::Update() {
    while (!actionFinished) {
        usleep(2000);
        Log();
    }
}

void IdleBar::AttachProgression(size_t count) {
    total = count;
    i = 0;
    progessionAttached = true;
}
void IdleBar::IncrementProgress() {
    ++i;
    if (i >= total) i = total;
}
void IdleBar::DetachProgression() {
    progessionAttached = false;
    total = i = 0;
}

// cout and cerr appear above the status bar
void IdleBar::Log() {
    // local timestamp: the display thread must not write endTime, Finish() does
    auto now = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double>(now - startTime).count();
    std::string timeStr = format_time(elapsed);

    std::string barLine;
    if (progessionAttached) {
        barLine = BuildBar(i, total) + "  (" + timeStr + ")";
    } else {
        barLine = "time elapsed    " + timeStr;
    }

    DrawFrame(barLine);
}

//#############################################################################
//#############################################################################

CallbackBuf::CallbackBuf(Callback cb) : callback(cb) {}

std::streambuf::int_type CallbackBuf::overflow(int_type ch) {
    if (ch != traits_type::eof()) {
        lineBuffer += static_cast<char>(ch);
        if (ch == '\n') {
            flushLine();
        }
    }
    return ch;
}

std::streamsize CallbackBuf::xsputn(const char* s, std::streamsize n) {
    for (std::streamsize k = 0; k < n; ++k) {
        overflow(static_cast<unsigned char>(s[k]));
    }
    return n;
}

int CallbackBuf::sync() {
    if (!lineBuffer.empty()) {
        flushLine();  // Flush even if it's not a full line
    }
    return 0;
}

void CallbackBuf::flushLine() {
    callback(lineBuffer);
    lineBuffer.clear();
}

// Callbacks for cout and cerr. Complete lines are moved into terminalOutput
// under the lock; the display thread picks them up on its next frame.
void coutHandler(const std::string& s) {
    std::lock_guard<std::mutex> lk(termMutex);
    for (char c : s) {
        coutLineBuffer += c;
        if (c == '\n') {
            terminalOutput += coutLineBuffer;
            coutLineBuffer.clear();
        }
    }
}

void cerrHandler(const std::string& s) {
    std::lock_guard<std::mutex> lk(termMutex);
    for (char c : s) {
        cerrLineBuffer += c;
        if (c == '\n') {
            terminalOutput += cerrLineBuffer;
            cerrLineBuffer.clear();
        }
    }
}