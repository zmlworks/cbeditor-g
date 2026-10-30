all:
	./build.sh
test:
	./tests/run.sh
clean:
	rm -rf out app.res.o
