# Where a Thread#raise, a Thread#kill or a throw from a trap handler takes effect is wherever the thread next takes
# interrupts, which a test does not control, so each lands in the view registry's own calls into Ruby only by chance
# (#237, #244). A test that must show one landed there makes rounds of what it always did, each attempt with its own
# assertions, until one has landed, up to ROUNDS rounds: a number only a registry nothing can land in should reach.
# The lowest rates measured, under ASan in the full suite, were 0.19 for raises and 0.22 for kills, so a round of 20
# kills misses less than one run in 100; even at 0.1, ten rounds all miss less than once in 10^9.
module LandingRounds
	ROUNDS = 10

	# Yields a round until one returns true, which it does if something landed in the registry during it.
	def until_landed(what)
		landed, rounds = false, 0
		until landed || rounds == ROUNDS
			rounds += 1
			landed = yield
		end
		assert(landed, "no #{what} landed in the registry in #{rounds} rounds: the test proves nothing")
	end
end
