// Immediate soundboard convolution for arbitrary streaming buffers.
// The first 256 taps are a direct FIR. The IR up to 4096 is shifted back by
// 256 samples and convolved in blocks, ready before those samples are needed;
// the rest in blocks of 2048 (SpreadConvolver), its latency inside the shift.
// The full impulse response is retained; no future input or MIDI is required.
#ifndef SYNTHPIANO_STREAMING_SOUNDBOARD_HPP
#define SYNTHPIANO_STREAMING_SOUNDBOARD_HPP
#include "piano.hpp"

namespace instrument {
namespace detail {
// The late part of a long response: uniformly partitioned in blocks of L, its output 2L samples late. One
// block's transform, products and inverse run during the next block, spread over its samples (push), so no
// stretch of the caller's audio pays them at once. Far fewer products per sample than in 256-sample blocks.
class SpreadConvolver {
    using complex = std::complex<double>;
    size_t L_ = 0, P_ = 0, bins_ = 0;
    std::vector<std::vector<complex>> H_[2], X_; // bins 0..L of each partition's and each input frame's spectrum
    std::vector<complex> frame_, Y_[2];
    std::vector<double> previous_, pending_, current_, outL_, outR_, nextL_, nextR_;
    size_t position_ = 0, head_ = 0, done_ = 0; // done_: tasks for pending_, 0 transform, 1..P_ products, P_+1 inverse

    size_t tasks() const noexcept { return P_+2; }
    void task(size_t t) noexcept {
        if (t == 0) { // the frame [previous_, pending_]
            for (size_t i=0; i<L_; ++i) { frame_[i] = previous_[i]; frame_[L_+i] = pending_[i]; }
            piano::detail::fft(frame_,false);
            std::copy_n(frame_.begin(),bins_,X_[head_].begin());
        } else if (t <= P_) {
            const size_t p = t-1;
            const double* x = reinterpret_cast<const double*>(X_[(head_+P_-p)%P_].data());
            const double* hL = reinterpret_cast<const double*>(H_[0][p].data());
            const double* hR = reinterpret_cast<const double*>(H_[1][p].data());
            double* yL = reinterpret_cast<double*>(Y_[0].data());
            double* yR = reinterpret_cast<double*>(Y_[1].data());
            for (size_t i=0; i<2*bins_; i+=2) {
                const double re = x[i], im = x[i+1];
                yL[i] += re*hL[i]-im*hL[i+1]; yL[i+1] += re*hL[i+1]+im*hL[i];
                yR[i] += re*hR[i]-im*hR[i+1]; yR[i+1] += re*hR[i+1]+im*hR[i];
            }
        } else { // both outputs real: one inverse transform of L + iR, the bins above L mirrored
            const complex j(0.0,1.0);
            for (size_t i=0; i<bins_; ++i) frame_[i] = Y_[0][i]+j*Y_[1][i];
            for (size_t i=1; i<L_; ++i) frame_[2*L_-i] = std::conj(Y_[0][i])+j*std::conj(Y_[1][i]);
            piano::detail::fft(frame_,true);
            for (size_t i=0; i<L_; ++i) { nextL_[i] = frame_[L_+i].real(); nextR_[i] = frame_[L_+i].imag(); }
            std::fill(Y_[0].begin(),Y_[0].end(),complex{}); std::fill(Y_[1].begin(),Y_[1].end(),complex{});
        }
    }
    void boundary() noexcept {
        for (; done_ < tasks(); ++done_) task(done_);
        outL_.swap(nextL_); outR_.swap(nextR_);
        head_ = (head_+1)%P_;
        previous_.swap(pending_); pending_.swap(current_);
        position_ = 0; done_ = 0;
    }
public:
    bool ready() const noexcept { return P_ != 0; }
    size_t partition_count() const noexcept { return P_; }
    size_t block() const noexcept { return L_; }
    // Setup only
    void init(const std::vector<double>& left, const std::vector<double>& right, size_t L) {
        const size_t n = std::max(left.size(),right.size());
        L_ = L; P_ = (n+L-1)/L; bins_ = L+1;
        const std::vector<double>* irs[2] = {&left,&right};
        for (int c=0; c<2; ++c) {
            H_[c].assign(P_,{});
            for (size_t p=0; p<P_; ++p) {
                std::vector<complex> h(2*L,0.0);
                for (size_t i=0; i<L; ++i) if (p*L+i < irs[c]->size()) h[i] = (*irs[c])[p*L+i];
                piano::detail::fft(h,false);
                h.resize(bins_);
                H_[c][p] = std::move(h);
            }
            Y_[c].assign(bins_,0.0);
        }
        X_.assign(P_,std::vector<complex>(bins_,0.0));
        frame_.assign(2*L,0.0);
        for (auto* v : {&previous_,&pending_,&current_,&outL_,&outR_,&nextL_,&nextR_}) v->assign(L,0.0);
        position_ = head_ = 0; done_ = tasks();
    }
    // Zero input from here on, every state (the output too) is zero
    size_t settle() const noexcept { return (P_+3)*L_; }
    // One sample in, the response's output 2L samples late out
    void push(double x, double& left, double& right) noexcept {
        left = outL_[position_]; right = outR_[position_];
        current_[position_] = x;
        if (++position_ == L_) boundary();
        else if ((position_ & 31) == 0) {
            const size_t target = tasks()*position_/L_;
            for (; done_ < target; ++done_) task(done_);
        }
    }
    // Asleep (settled): n zero samples in, only the block phase moves on
    void skip(size_t n) noexcept {
        while (n) {
            const size_t m = std::min(n,L_-position_);
            std::fill_n(current_.begin()+position_,m,0.0);
            position_ += m; n -= m;
            if (position_ == L_) { previous_.swap(pending_); pending_.swap(current_); position_ = 0; done_ = tasks(); }
        }
    }
    void reset() noexcept {
        for (auto& x : X_) std::fill(x.begin(),x.end(),complex{});
        for (auto& y : Y_) std::fill(y.begin(),y.end(),complex{});
        for (auto* v : {&previous_,&pending_,&current_,&outL_,&outR_,&nextL_,&nextR_}) std::fill(v->begin(),v->end(),0.0);
        position_ = head_ = 0; done_ = tasks();
    }
};

class StreamingSoundboard {
    static constexpr size_t block = piano::BLOCK_SIZE;
    static constexpr size_t far_block = 2048; // from 2*far_block on, the response goes to far_
    piano::PartitionedConvolver tail_;
    SpreadConvolver far_;
    std::array<double,block> head_left_{}, head_right_{}, input_{}, tail_left_{}, tail_right_{};
    std::array<double,2*block> history_{}; // mirrored for contiguous FIR reads
    size_t head_size_ = 0, position_ = 0, cursor_ = 0;
    size_t zeros_ = 0, settle_ = 0; // input exactly zero for zeros_ samples; from settle_ on, every state is zero

    void swap(StreamingSoundboard& other) noexcept {
        std::swap(tail_,other.tail_); std::swap(far_,other.far_);
        head_left_.swap(other.head_left_); head_right_.swap(other.head_right_);
        input_.swap(other.input_); tail_left_.swap(other.tail_left_); tail_right_.swap(other.tail_right_);
        history_.swap(other.history_);
        std::swap(head_size_,other.head_size_); std::swap(position_,other.position_); std::swap(cursor_,other.cursor_);
        std::swap(zeros_,other.zeros_); std::swap(settle_,other.settle_);
    }
    static bool overlaps(const double* a, const double* b, size_t count) noexcept {
        if (!count) return false;
        std::less<const double*> before;
        return before(a,b+count) && before(b,a+count);
    }
public:
    StreamingSoundboard() = default;
    StreamingSoundboard(const StreamingSoundboard&) = delete;
    StreamingSoundboard& operator=(const StreamingSoundboard&) = delete;
    StreamingSoundboard(StreamingSoundboard&& other) noexcept { swap(other); }
    StreamingSoundboard& operator=(StreamingSoundboard&& other) noexcept {
        if (this != &other) { StreamingSoundboard replacement(std::move(other)); swap(replacement); }
        return *this;
    }
    bool ready() const noexcept { return head_size_ != 0; }
    // Setup only. Failed initialization preserves the existing IR and history.
    void init(const std::vector<double>& left, const std::vector<double>& right) {
        piano::detail::validate_ir(left,right);
        StreamingSoundboard replacement;
        replacement.head_size_ = std::min(block,std::max(left.size(),right.size()));
        std::copy_n(left.begin(),std::min(block,left.size()),replacement.head_left_.begin());
        std::copy_n(right.begin(),std::min(block,right.size()),replacement.head_right_.begin());
        // 256 to 2*far_block in blocks of 256, the rest in blocks of far_block, its 2*far_block latency hidden;
        // only for a long response (the soundboard's tail): for a short one the large transforms cost more
        const size_t n = std::max(left.size(),right.size());
        const size_t split = n >= 2*far_block+8*far_block ? 2*far_block : n;
        const auto part = [](const std::vector<double>& ir, size_t from, size_t to) {
            return std::vector<double>(ir.begin()+std::min(from,ir.size()),ir.begin()+std::min(to,ir.size()));
        };
        if (n > block)
            replacement.tail_.init(part(left,block,split),part(right,block,split));
        if (n > split)
            replacement.far_.init(part(left,split,left.size()),part(right,split,right.size()),far_block);
        // the history, the pending tail and every partition's spectrum have seen only zeros by then
        replacement.settle_ = (replacement.tail_.partition_count()+2)*block
                            + (replacement.far_.ready() ? replacement.far_.settle() : 0);
        replacement.zeros_ = replacement.settle_;
        swap(replacement);
    }
    // No allocation or deallocation during processing/reset. Input can be exactly
    // either output; partial overlap and overlapping output channels are rejected.
    // All validation precedes mutation. Zero-length views may have null pointers.
    void process(piano::ConstAudioBuffer input, piano::AudioBuffer left, piano::AudioBuffer right) {
        if (!ready()) throw std::logic_error("instrument: soundboard is not initialized");
        if (input.size != left.size || input.size != right.size)
            throw std::invalid_argument("instrument: soundboard buffer sizes differ");
        piano::detail::validate_buffer(input.data,input.size);
        piano::detail::validate_buffer(left.data,left.size);
        piano::detail::validate_buffer(right.data,right.size);
        if (overlaps(left.data,right.data,input.size)
            || (input.data != left.data && overlaps(input.data,left.data,input.size))
            || (input.data != right.data && overlaps(input.data,right.data,input.size)))
            throw std::invalid_argument("instrument: soundboard buffers overlap");
        // Asleep: the input has been exactly zero for longer than the response, so the output is exactly zero.
        // Only the block phase moves on, so waking up computes what running through the silence would have.
        if (zeros_ >= settle_) {
            size_t silent = 0;
            while (silent < input.size && input.data[silent] == 0.0) ++silent;
            if (silent == input.size) {
                std::fill_n(left.data,input.size,0.0);
                std::fill_n(right.data,input.size,0.0);
                position_ = (position_+input.size)%block;
                cursor_ = (cursor_+block-input.size%block)%block;
                if (far_.ready()) far_.skip(input.size);
                return;
            }
        }
        for (size_t i=0; i<input.size; ++i) {
            const double x = input.data[i];
            zeros_ = x == 0.0 ? std::min(zeros_+1,settle_) : 0;
            input_[position_] = x;
            cursor_ = (cursor_+block-1)%block;
            history_[cursor_] = history_[cursor_+block] = x;
            const double* history = history_.data()+cursor_;
            // four partial sums per channel, so the loop vectorizes
            double ls[4] = {}, rs[4] = {};
            size_t tap = 0;
            for (; tap+4<=head_size_; tap+=4)
                for (size_t k=0; k<4; ++k) {
                    ls[k] += history[tap+k]*head_left_[tap+k];
                    rs[k] += history[tap+k]*head_right_[tap+k];
                }
            double l = (ls[0]+ls[1])+(ls[2]+ls[3]), r = (rs[0]+rs[1])+(rs[2]+rs[3]);
            for (; tap<head_size_; ++tap) {
                l += history[tap]*head_left_[tap];
                r += history[tap]*head_right_[tap];
            }
            if (far_.ready()) {
                double fl, fr;
                far_.push(x,fl,fr);
                l += fl; r += fr;
            }
            left.data[i] = l+tail_left_[position_];
            right.data[i] = r+tail_right_[position_];
            if (++position_ == block) {
                if (tail_.ready()) tail_.process({input_.data(),block},
                    {tail_left_.data(),block},{tail_right_.data(),block});
                position_ = 0;
            } else if ((position_ & 31) == 0 && tail_.ready())
                tail_.advance(position_); // the tail's older partitions, spread over the block
        }
    }
    void reset() noexcept {
        tail_.reset(); far_.reset(); input_.fill(0); tail_left_.fill(0); tail_right_.fill(0);
        history_.fill(0); position_ = cursor_ = 0; zeros_ = settle_;
    }
};
} // namespace detail
} // namespace instrument
#endif
