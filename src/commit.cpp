#include <sys/eventfd.h>

#include "wlserver.hpp"
#include "rendervulkan.hpp"
#include "steamcompmgr.hpp"
#include "commit.h"

#include "gpuvis_trace_utils.h"

extern gamescope::CAsyncWaiter<gamescope::Rc<commit_t>> g_ImageWaiter;

namespace gamescope
{
    static constexpr size_t k_uMaxPooledEventFds = 16;

    class CPooledEventFd final : public IWaitable, public std::enable_shared_from_this<CPooledEventFd>
    {
    public:
        explicit CPooledEventFd( int nFd )
            : m_nFd{ nFd }
        {
        }

        ~CPooledEventFd() override
        {
            if ( m_nFd >= 0 )
            {
                close( m_nFd );
                m_nFd = -1;
            }
        }

        int GetFD() final { return m_nFd; }

        void Arm( Rc<commit_t> pCommit )
        {
            std::lock_guard lock( m_Mutex );
            m_pCommit = std::move( pCommit );
        }

        void DisarmAfterBindFailure()
        {
            bool bReturn = false;
            {
                std::lock_guard lock( m_Mutex );
                m_pCommit = nullptr;
                bReturn = !m_bCancelled && m_nFd >= 0;
            }
            if ( bReturn )
                ReturnToPool( shared_from_this() );
        }

        void Cancel()
        {
            std::shared_ptr<CPooledEventFd> pSelf = shared_from_this();
            std::lock_guard lock( m_Mutex );
            if ( m_bCancelled )
                return;
            m_bCancelled = true;
            m_pCommit = nullptr;
            if ( m_nFd >= 0 )
            {
                g_ImageWaiter.RemovePersistentWaitable( pSelf );
                close( m_nFd );
                m_nFd = -1;
            }
        }

        void OnPollIn() final
        {
            std::shared_ptr<CPooledEventFd> pSelf = shared_from_this();
            Rc<commit_t> pCommit;
            bool bReturnToPool = false;
            {
                std::lock_guard lock( m_Mutex );
                if ( m_bCancelled || m_nFd < 0 )
                    return;

                uint64_t ulVal = 0;
                ssize_t nRead = read( m_nFd, &ulVal, sizeof( ulVal ) );
                if ( nRead < 0 && errno == EAGAIN )
                    return;

                pCommit = std::exchange( m_pCommit, nullptr );
                bReturnToPool = ( nRead == sizeof( ulVal ) );
                if ( !bReturnToPool )
                {
                    m_bCancelled = true;
                    g_ImageWaiter.RemovePersistentWaitable( pSelf );
                    close( m_nFd );
                    m_nFd = -1;
                }
            }

            // Return to pool only after OnPollIn has drained the eventfd.
            if ( bReturnToPool )
                ReturnToPool( std::move( pSelf ) );

            if ( pCommit )
                pCommit->OnPooledFenceSignalled( this );
        }

        void OnPollHangUp() final
        {
            std::shared_ptr<CPooledEventFd> pSelf = shared_from_this();
            Rc<commit_t> pCommit;
            {
                std::lock_guard lock( m_Mutex );
                if ( m_bCancelled )
                    return;
                m_bCancelled = true;
                pCommit = std::exchange( m_pCommit, nullptr );
                if ( m_nFd >= 0 )
                {
                    g_ImageWaiter.RemovePersistentWaitable( pSelf );
                    close( m_nFd );
                    m_nFd = -1;
                }
            }

            if ( pCommit )
                pCommit->OnPooledFenceHangUp( this );
        }

        static std::shared_ptr<CPooledEventFd> Acquire()
        {
            {
                std::lock_guard lock( s_PoolMutex );
                if ( !s_Pool.empty() )
                {
                    auto pSlot = std::move( s_Pool.back() );
                    s_Pool.pop_back();
                    return pSlot;
                }
            }

            int nFd = eventfd( 0, EFD_CLOEXEC | EFD_NONBLOCK );
            if ( nFd < 0 )
                return nullptr;

            auto pSlot = std::make_shared<CPooledEventFd>( nFd );
            if ( !g_ImageWaiter.AddPersistentWaitable( pSlot.get() ) )
                return nullptr;

            return pSlot;
        }

        static void ReturnToPool( std::shared_ptr<CPooledEventFd> pSlot )
        {
            {
                std::lock_guard lock( s_PoolMutex );
                if ( !s_bShutdown && s_Pool.size() < k_uMaxPooledEventFds )
                {
                    s_Pool.push_back( std::move( pSlot ) );
                    return;
                }
            }
            // Pool is full or shutting down; close and unregister cleanly.
            pSlot->Cancel();
        }

        static void ShutdownPool()
        {
            std::vector<std::shared_ptr<CPooledEventFd>> slots;
            {
                std::lock_guard lock( s_PoolMutex );
                s_bShutdown = true;
                slots.swap( s_Pool );
            }
            for ( auto &pSlot : slots )
                pSlot->Cancel();
        }

    private:
        std::mutex m_Mutex;
        int m_nFd = -1;
        Rc<commit_t> m_pCommit;
        bool m_bCancelled = false;

        static inline std::mutex s_PoolMutex;
        static inline std::vector<std::shared_ptr<CPooledEventFd>> s_Pool;
        static inline bool s_bShutdown = false;
    };
}

void ShutdownCommitEventFdPool()
{
    gamescope::CPooledEventFd::ShutdownPool();
}

commit_t::commit_t()
{
    static uint64_t maxCommmitID = 0;
    commitID = ++maxCommmitID;
}
commit_t::~commit_t()
{
    std::shared_ptr<gamescope::CPooledEventFd> pPooled;
    {
        std::unique_lock lock( m_WaitableCommitStateMutex );
        pPooled = std::exchange( m_pPooledEventFd, nullptr );
        CloseFenceInternal();
    }
    if ( pPooled )
        pPooled->Cancel();

    if ( vulkanTex != nullptr )
        vulkanTex = nullptr;

    wlserver_emit( [present_timing = std::move( present_timing ), presentation_feedbacks = std::move( presentation_feedbacks ), buf = buf]() mutable
    {
        wlserver_present_timing_discard( present_timing );
        wlserver_presentation_feedback_discard( presentation_feedbacks );
        wlr_buffer_unlock( buf );
    } );
}

GamescopeAppTextureColorspace commit_t::colorspace() const
{
    VkColorSpaceKHR colorspace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    if (feedback && vulkanTex)
        colorspace = feedback->vk_colorspace;

    if (!vulkanTex)
        return GAMESCOPE_APP_TEXTURE_COLORSPACE_LINEAR;

    return VkColorSpaceToGamescopeAppTextureColorSpace(vulkanTex->format(), colorspace);
}

int commit_t::GetFD()
{
    return m_nCommitFence;
}

void commit_t::OnPollIn()
{
    gpuvis_trace_end_ctx_printf( commitID, "wait fence" );

    {
        std::unique_lock lock( m_WaitableCommitStateMutex );
        if ( !CloseFenceInternal() )
            return;
    }

    Signal();

    nudge_steamcompmgr();
}

void commit_t::Signal()
{
    uint64_t now = get_time_in_nanos();
    present_time = now;

    // TODO: Move this so it's called in the main loop.
    // Instead of looping over all the windows like before.
    // When we get the new IWaitable stuff in there.
    {
        std::unique_lock< std::mutex > lock( m_pDoneCommits->listCommitsDoneLock );
        m_pDoneCommits->listCommitsDone.push_back( CommitDoneEntry_t{
            .winSeq = win_seq,
            .commitID = commitID,
            .desiredPresentTime = present_timing.target,
            .timingFlags = present_timing.flags,
            .route = present_timing.route,
            .fifo = fifo,
        } );
    }

    if ( m_bMangoNudge )
        mangoapp_nudge_app_frame( k_uMangoappLegacyMsgType, now );
    if ( m_uMangoMsgType != 0 )
        mangoapp_nudge_app_frame( m_uMangoMsgType, now );
}

void commit_t::OnPollHangUp()
{
    {
        std::unique_lock lock( m_WaitableCommitStateMutex );
        if ( !CloseFenceInternal() )
            return;
    }

    abandoned = true;
    nudge_steamcompmgr();
}

bool commit_t::IsPerfOverlayFIFO()
{
    return fifo || is_steam;
}

// Returns true if we had a fence that was closed.
bool commit_t::CloseFenceInternal()
{
    if ( m_nCommitFence < 0 )
        return false;

    // Do not recreate an Rc after deletion has started.
    if ( HasLiveReferences() )
        g_ImageWaiter.RemoveWaitable( this );
    close( m_nCommitFence );
    m_nCommitFence = -1;
    return true;
}

void commit_t::SetFence( int nFence, bool bMangoNudge, uint32_t uMangoMsgType, const std::shared_ptr<CommitDoneList_t> &pDoneCommits )
{
    std::shared_ptr<gamescope::CPooledEventFd> pOldPooled;
    {
        std::unique_lock lock( m_WaitableCommitStateMutex );
        pOldPooled = std::exchange( m_pPooledEventFd, nullptr );
        CloseFenceInternal();

        m_nCommitFence = nFence;
        m_bMangoNudge = bMangoNudge;
        m_uMangoMsgType = uMangoMsgType;
        m_pDoneCommits = pDoneCommits;
    }
    if ( pOldPooled )
        pOldPooled->Cancel();
}

bool commit_t::ArmTimelineWait( const gamescope::CAcquireTimelinePoint &point, bool bMangoNudge, uint32_t uMangoMsgType, const std::shared_ptr<CommitDoneList_t> &pDoneCommits, bool &bOutKnownReady )
{
    bOutKnownReady = false;

    int32_t nSignalled = point.QuerySignalled();
    if ( nSignalled < 0 )
        return false;

    if ( nSignalled > 0 )
    {
        SetFence( -1, bMangoNudge, uMangoMsgType, pDoneCommits );
        bOutKnownReady = true;
        return true;
    }

    auto pSlot = gamescope::CPooledEventFd::Acquire();
    if ( !pSlot )
        return false;

    std::shared_ptr<gamescope::CPooledEventFd> pOldPooled;
    {
        std::unique_lock lock( m_WaitableCommitStateMutex );
        pOldPooled = std::exchange( m_pPooledEventFd, pSlot );
        CloseFenceInternal();

        m_nCommitFence = -1;
        m_bMangoNudge = bMangoNudge;
        m_uMangoMsgType = uMangoMsgType;
        m_pDoneCommits = pDoneCommits;
    }
    if ( pOldPooled )
        pOldPooled->Cancel();

    // Arm before ioctl so an immediate signal sees this commit.
    pSlot->Arm( this );

    if ( !point.BindEventFd( pSlot->GetFD() ) )
    {
        pSlot->DisarmAfterBindFailure();
        std::unique_lock lock( m_WaitableCommitStateMutex );
        if ( m_pPooledEventFd == pSlot )
            m_pPooledEventFd = nullptr;
        return false;
    }

    return true;
}

void commit_t::OnPooledFenceSignalled( gamescope::CPooledEventFd *pSlot )
{
    gpuvis_trace_end_ctx_printf( commitID, "wait fence" );

    {
        std::unique_lock lock( m_WaitableCommitStateMutex );
        if ( m_pPooledEventFd.get() != pSlot )
            return;
        m_pPooledEventFd = nullptr;
    }

    Signal();
    nudge_steamcompmgr();
}

void commit_t::OnPooledFenceHangUp( gamescope::CPooledEventFd *pSlot )
{
    {
        std::unique_lock lock( m_WaitableCommitStateMutex );
        if ( m_pPooledEventFd.get() != pSlot )
            return;
        m_pPooledEventFd = nullptr;
    }

    abandoned = true;
    nudge_steamcompmgr();
}

void calc_scale_factor(GamescopeUpscaleScaler eScaler, float &out_scale_x, float &out_scale_y, float sourceWidth, float sourceHeight);
void calc_scale_factor_scaler(GamescopeUpscaleScaler eScaler, float &out_scale_x, float &out_scale_y, float sourceWidth, float sourceHeight);

bool commit_t::ShouldPreemptivelyUpscale( GamescopeUpscaleFilter eFilter, GamescopeUpscaleScaler eScaler )
{
    // Don't pre-emptively upscale if we are not a FIFO commit.
    // Don't want to FSR upscale 1000fps content.
    if ( !fifo )
        return false;

    // If we support the upscaling filter in hardware, don't
    // pre-emptively do it via shaders.
    if ( DoesHardwareSupportUpscaleFilter( eFilter ) )
        return false;

    if ( !vulkanTex )
        return false;

    float flScaleX = 1.0f;
    float flScaleY = 1.0f;
    // I wish this function was more programatic with its inputs, but it does do exactly what we want right now...
    // It should also return a std::pair or a glm uvec
    calc_scale_factor( eScaler, flScaleX, flScaleY, vulkanTex->width(), vulkanTex->height() );

    // The pre-emptive paint forces the global scale to one, so judge magnification without it and on both axes like the paint path.
    if ( ResolveUpscaleFilter( eFilter, colorspace(), vulkanTex->isYcbcr() ) == GamescopeUpscaleFilter::SGSR )
    {
        float flUpscaleX = 1.0f;
        float flUpscaleY = 1.0f;
        calc_scale_factor_scaler( eScaler, flUpscaleX, flUpscaleY, vulkanTex->width(), vulkanTex->height() );
        if ( flUpscaleX <= 1.0f || flUpscaleY <= 1.0f )
            return false;
    }

    return !close_enough( flScaleX, 1.0f ) || !close_enough( flScaleY, 1.0f );
}
