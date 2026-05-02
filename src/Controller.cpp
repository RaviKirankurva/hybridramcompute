#include "Controller.h"
#include "SALP.h"
#include "ALDRAM.h"
#include "TLDRAM.h"
#include <iostream>
#include <string>

using namespace ramulator;
using namespace std;

/******** USER CONFIG ********/
static bool user_config_done = false;
static int mode = 0; // 0=LOCAL, 1=CXL, 2=HYBRID  // added by Ravi
static int precision_mode = 2; // 0=FP32,1=FP16,2=INT8

namespace ramulator
{

/**************** SALP HELPERS ****************/
static vector<int> get_offending_subarray(DRAM<SALP>* channel, vector<int> & addr_vec){
    int sa_id = 0;
    auto rank = channel->children[addr_vec[int(SALP::Level::Rank)]];
    auto bank = rank->children[addr_vec[int(SALP::Level::Bank)]];
    auto sa = bank->children[addr_vec[int(SALP::Level::SubArray)]];
    for (auto sa_other : bank->children)
        if (sa != sa_other && sa_other->state == SALP::State::Opened){
            sa_id = sa_other->id;
            break;
        }
    vector<int> offending = addr_vec;
    offending[int(SALP::Level::SubArray)] = sa_id;
    offending[int(SALP::Level::Row)] = -1;
    return offending;
}

template <>
vector<int> Controller<SALP>::get_addr_vec(SALP::Command cmd, list<Request>::iterator req){
    if (cmd == SALP::Command::PRE_OTHER)
        return get_offending_subarray(channel, req->addr_vec);
    else
        return req->addr_vec;
}

template <>
bool Controller<SALP>::is_ready(list<Request>::iterator req){
    SALP::Command cmd = get_first_cmd(req);
    if (cmd == SALP::Command::PRE_OTHER){
        vector<int> addr_vec = get_offending_subarray(channel, req->addr_vec);
        return channel->check(cmd, addr_vec.data(), clk);
    }
    else return channel->check(cmd, req->addr_vec.data(), clk);
}

template <>
void Controller<ALDRAM>::update_temp(ALDRAM::Temp current_temperature){
    channel->spec->aldram_timing(current_temperature);
}


/**************** TLDRAM CONTROLLER ****************/
template <>
void Controller<TLDRAM>::tick(){

    clk++;

    /*********** USER INPUT (ONLY ONCE) ***********/
    if (!user_config_done) {
        string mem_choice, prec_choice;

        cout << "\nSelect Memory Mode (local / cxl / hybrid): ";
        cin >> mem_choice;

        if (mem_choice == "local") mode = 0;
        else if (mem_choice == "cxl") mode = 1;
        else mode = 2; // HYBRID

        cout << "Select Precision (FP32 / FP16 / INT8): ";
        cin >> prec_choice;

        if (prec_choice == "FP32") precision_mode = 0;
        else if (prec_choice == "FP16") precision_mode = 1;
        else precision_mode = 2;

        cout << "\n===== CONFIG SELECTED =====\n";

        if (mode == 0)
            cout << "Memory: LOCAL DRAM\n";
        else if (mode == 1)
            cout << "Memory: CXL DRAM\n";
        else
            cout << "Memory: HYBRID DRAM\n";

        cout << "Precision: " 
             << (precision_mode == 0 ? "FP32" :
                precision_mode == 1 ? "FP16" : "INT8") << endl;

        if (mode == 1)
            cout << "Architecture: CPU → CXL → DRAM + Compute\n";
        else if (mode == 0)
            cout << "Architecture: CPU → Local DRAM + Compute\n";
        else
            cout << "Architecture: CPU → Hybrid (Local + CXL)\n";

        cout << "===========================\n\n";

        user_config_done = true;
    }

    /******** NORMAL FLOW ********/
    req_queue_length_sum += readq.size() + writeq.size();
    read_req_queue_length_sum += readq.size();
    write_req_queue_length_sum += writeq.size();

    /*** COMPLETE REQUESTS ***/
    if (pending.size()) {
        Request& req = pending[0];
        if (req.depart <= clk) {

            if (req.depart - req.arrive > 1) {
                read_latency_sum += req.depart - req.arrive;
                channel->update_serving_requests(req.addr_vec.data(), -1, clk);
            }

            req.callback(req);
            pending.pop_front();
        }
    }

    /*** REFRESH ***/
    refresh->tick_ref();

    /*** WRITE MODE SWITCH ***/
    if (!write_mode) {
        if (writeq.size() >= int(0.8 * writeq.max))
            write_mode = true;
    } else {
        if (writeq.size() <= int(0.2 * writeq.max) && readq.size() != 0)
            write_mode = false;
    }

    /*** PICK REQUEST ***/
    Queue* queue = !write_mode ? &readq : &writeq;
    if (otherq.size())
        queue = &otherq;

    auto req = scheduler->get_head(queue->q);

    if (req == queue->q.end() || !is_ready(req)) {
        auto cmd = TLDRAM::Command::PRE;
        vector<int> victim = rowpolicy->get_victim(cmd);
        if (!victim.empty())
            issue_cmd(cmd, victim);
        return;
    }

    /*** FIRST COMMAND TRACKING ***/
    if (req->is_first_command) {
        req->is_first_command = false;

        if (req->type == Request::Type::READ || req->type == Request::Type::WRITE)
            channel->update_serving_requests(req->addr_vec.data(), 1, clk);
    }

    /*** ISSUE CMD ***/
    auto cmd = get_first_cmd(req);
    issue_cmd(cmd, get_addr_vec(cmd, req));

    if (cmd != channel->spec->translate[int(req->type)])
        return;

    /******** YOUR ARCHITECTURE ********/
    if (req->type == Request::Type::READ) {

        int dram_latency = channel->spec->read_latency;

        /***** MODE DECISION (added by Ravi) *****/
        bool is_remote = false;

        if (mode == 0) {
            is_remote = false; // LOCAL
        }
        else if (mode == 1) {
            is_remote = true;  // CXL
        }
        else {
            // HYBRID dynamic
            int load = readq.size() + writeq.size();
            int pending_load = pending.size();
            int threshold = 32;

            is_remote = (load + pending_load > threshold);

            // Debug (optional)
            if (clk % 200000000 == 0) {
                cout << "[HYBRID] load=" << load
                     << " pending=" << pending_load
                     << " → " << (is_remote ? "CXL" : "LOCAL") << endl;
            }
        }

        /*** COMPUTE LATENCY ***/
        int compute_delay =
            (precision_mode == 0) ? 200 :
            (precision_mode == 1) ? 120 : 60;

        /*** CXL PENALTY ***/
        int cxl_latency = is_remote ? 300 : 0;

        /*** TOTAL LATENCY ***/
        int total_latency = dram_latency + compute_delay + cxl_latency;

        req->depart = clk + total_latency;

        pending.push_back(*req);
    }
    else if (req->type == Request::Type::WRITE) {
        channel->update_serving_requests(req->addr_vec.data(), -1, clk);
    }

    queue->q.erase(req);
}


/******** TLDRAM NO AUTOPRECHARGE ********/
template<>
void Controller<TLDRAM>::cmd_issue_autoprecharge(
    typename TLDRAM::Command& cmd,
    const vector<int>& addr_vec) {
    return;
}

} // namespace ramulator
